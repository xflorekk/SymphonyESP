/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ASRC_TCP_H
#define ASRC_TCP_H

#include "adec.h"
#include "ai2s.h"
#include "pipeline.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file asrc_tcp.h
 * @brief Klient TCP audio w modelu PULL (GET_CHUNK) dla potoku pipeline.
 *
 * @section proto_spec Kontrakt protokołu sieciowego (Big-Endian / Network Byte
 * Order)
 *
 * Po zestawieniu połączenia TCP (ESP32 = klient, PC = serwer danych):
 *
 * 1. Żądanie bloku danych (ESP32 -> PC, 12 bajtów):
 *    +----------------+----------------+----------------+
 *    | magic (4 B)    | offset (4 B)   | length (4 B)   |
 *    | 0x4743484B     | uint32_t BE    | uint32_t BE    |
 *    | ("GCHK")       | pozycja w B    | żądany rozmiar |
 *    +----------------+----------------+----------------+
 *    - length > 0 : prośba o przesłanie maksymalnie `length` bajtów od
 * `offset`.
 *    - length == 0: grzecznościowe zamknięcie sesji przez klienta (BYE).
 *
 * 2. Odpowiedź z blokiem danych (PC -> ESP32, 8 bajtów nagłówka + payload):
 *    +----------------+----------------+-------------------------------+
 *    | magic (4 B)    | payload_len(4B)| payload (payload_len bajtów)  |
 *    | 0x4443484B     | uint32_t BE    | surowe bajty strumienia audio |
 *    | ("DCHK")       |                |                               |
 *    +----------------+----------------+-------------------------------+
 *    - payload_len == 0         : czysty koniec strumienia (EOS / EOF).
 *    - 0 < payload_len < length : ostatni niepełny blok (kolejny odczyt -> EOS)
 *                                 lub blok przycięty przez serwer.
 *    - payload_len == 0xFFFFFFFF: błąd po stronie serwera PC (np. błąd odczytu
 * pliku).
 *
 * @section thread_safety Bezpieczeństwo wątkowe
 * - `asrc_tcp_init()` / `asrc_tcp_deinit()` wywoływać z jednego wątku
 * kontrolnego, gdy źródło nie jest aktywnie używane przez `pipeline`.
 * - `asrc_tcp_set_target()` wywoływać wyłącznie w stanie zamkniętym (przed
 * `PLAY`).
 * - `asrc_tcp_abort()` oraz `asrc_tcp_get_diag()` są bezpieczne do wywołania z
 * dowolnego wątku (np. wątku komend portu 5000) w trakcie trwania operacji
 * sieciowych.
 */

/* ============================================================================
 * Stałe protokołu i wartości domyślne
 * ============================================================================
 */

#define ASRC_TCP_REQ_MAGIC 0x4743484BUL    /**< "GCHK" */
#define ASRC_TCP_RESP_MAGIC 0x4443484BUL   /**< "DCHK" */
#define ASRC_TCP_RESP_ERR_LEN 0xFFFFFFFFUL /**< Sygnalizacja błędu serwera */

#define ASRC_TCP_REQ_HDR_BYTES 12U
#define ASRC_TCP_RESP_HDR_BYTES 8U

#define ASRC_TCP_MAX_HOST_LEN 64U
#define ASRC_TCP_DEFAULT_CHUNK_BYTES (16U * 1024U)
#define ASRC_TCP_MIN_CHUNK_BYTES 1024U
#define ASRC_TCP_MAX_CHUNK_BYTES (64U * 1024U)

#define ASRC_TCP_DEFAULT_CONN_TMO_MS 3000U
#define ASRC_TCP_DEFAULT_RESP_TMO_MS 2000U
#define ASRC_TCP_DEFAULT_POLL_MS 50U

/* ============================================================================
 * Kody statusu i typy uchwytów
 * ============================================================================
 */

typedef enum {
  ASRC_TCP_OK = 0,      /**< Operacja zakończona sukcesem */
  ASRC_TCP_ERR_ARG,     /**< Nieprawidłowy wskaźnik lub parametr konfiguracji */
  ASRC_TCP_ERR_STATE,   /**< Niedozwolony stan źródła dla danej operacji */
  ASRC_TCP_ERR_NO_MEM,  /**< Brak pamięci na bufor pośredni bloku */
  ASRC_TCP_ERR_NET,     /**< Błąd gniazda TCP (connect / send / recv) */
  ASRC_TCP_ERR_TIMEOUT, /**< Przekroczony czas oczekiwania na połączenie/blok */
  ASRC_TCP_ERR_PROTO, /**< Błędny nagłówek DCHK lub błąd zgłoszony przez serwer
                       */
  ASRC_TCP_ERR_ABORTED, /**< Operacja przerwana przez asrc_tcp_abort() */
} asrc_tcp_err_t;

/** Nieprzezroczysty uchwyt klienta TCP audio */
typedef struct asrc_tcp_ctx *asrc_tcp_t;

/**
 * @brief Statyczny obszar pamięci dla instancji klienta (zero alokacji w SRAM).
 */
typedef struct {
  _Alignas(8) uint8_t opaque[256];
} asrc_tcp_handle_storage_t;

/* ============================================================================
 * Konfiguracja i diagnostyka
 * ============================================================================
 */

/**
 * @brief Konfiguracja klienta TCP audio (model PULL).
 */
typedef struct {
  const char *
      host;      /**< Adres IPv4 serwera PC (np. "10.0.1.128"); może być NULL,
                      jeśli zostanie ustawiony później przez asrc_tcp_set_target() */
  uint16_t port; /**< Port TCP serwera danych na PC (np. 8000) */
  uint32_t
      chunk_bytes; /**< Rozmiar żądanego bloku GCHK w bajtach [1024..65536];
                        0 = domyślnie ASRC_TCP_DEFAULT_CHUNK_BYTES (16 KB) */
  uint8_t *chunk_buf; /**< Opcjonalny bufor pośredni o rozmiarze >= chunk_bytes
                           (zalecana alokacja z PSRAM); NULL = wewnętrzna
                         alokacja w PSRAM */
  uint32_t connect_timeout_ms; /**< Maks. czas na zestawienie połączenia TCP (0
                                  = 3000 ms) */
  uint32_t chunk_timeout_ms; /**< Maks. czas na odebranie pełnego bloku DCHK (0
                                = 2000 ms) */
  uint32_t
      poll_step_ms; /**< Kwant sprawdzania flagi abort w select() (0 = 50 ms) */
  uint32_t frame_align_bytes; /**< Wyrównanie odczytu dla raw PCM (np. 4 lub 8
                                 B); 0 = brak */
} asrc_tcp_cfg_t;

/**
 * @brief Liczniki diagnostyczne sesji klienta TCP.
 */
typedef struct {
  uint64_t rx_bytes; /**< Łączna liczba odebranych bajtów ładunku audio (bez
                        nagłówków) */
  uint64_t tx_bytes; /**< Łączna liczba wysłanych bajtów żądań GCHK */
  uint32_t chunks_requested; /**< Liczba wysłanych żądań GCHK (length > 0) */
  uint32_t chunks_completed; /**< Liczba kompletnie odebranych bloków DCHK */
  uint32_t short_chunks; /**< Liczba bloków DCHK mniejszych niż żądane length */
  uint32_t timeout_cnt;  /**< Liczba przekroczeń czasu connect_timeout_ms /
                            chunk_timeout_ms */
  uint32_t proto_err_cnt; /**< Liczba błędów nagłówka DCHK lub kodów
                             ASRC_TCP_RESP_ERR_LEN */
  uint32_t
      sock_err_cnt; /**< Liczba błędów gniazda (errno != EAGAIN/EWOULDBLOCK) */
  uint32_t last_rtt_ms; /**< Czas od wysłania GCHK do odebrania nagłówka DCHK
                           ostatniego bloku */
  uint32_t max_rtt_ms; /**< Maksymalny zarejestrowany RTT bloku w bieżącej sesji
                          [ms] */
  uint32_t current_offset; /**< Aktualny offset bajtowy w strumieniu po stronie
                              klienta */
  bool is_connected; /**< true, gdy gniazdo TCP jest aktualnie połączone z
                        serwerem */
} asrc_tcp_diag_t;

/* ============================================================================
 * Cykl życia i konfiguracja celu strumienia
 * ============================================================================
 */

/**
 * @brief Inicjalizuje klienta TCP audio w przekazanym obszarze pamięci.
 *
 * @param[out] storage Wskaźnik na statyczny bufor struktury klienta.
 * @param[in]  cfg     Konfiguracja klienta.
 * @param[out] out_src Wyjściowy uchwyt klienta.
 * @return ASRC_TCP_OK lub kod błędu.
 */
asrc_tcp_err_t asrc_tcp_init(asrc_tcp_handle_storage_t *storage,
                             const asrc_tcp_cfg_t *cfg, asrc_tcp_t *out_src);

/**
 * @brief Zwalnia zasoby klienta (zamyka ewentualne gniazdo i zwalnia chunk_buf,
 *        jeśli był zaalokowany wewnętrznie).
 */
void asrc_tcp_deinit(asrc_tcp_t src);

/**
 * @brief Ustawia docelowy serwer PC oraz parametry pliku/strumienia przed
 * startem odtwarzania.
 *
 * Wywoływane przez warstwę sterującą (np. po odebraniu komendy PLAY na porcie
 * 5000). Automatycznie czyści flagę abort i zeruje bufor pośredni.
 *
 * @param[in] src          Uchwyt klienta.
 * @param[in] host         Adres IPv4 serwera PC (np. "10.0.1.128").
 * @param[in] port         Port TCP serwera danych na PC.
 * @param[in] total_bytes  Całkowity rozmiar pliku w bajtach; 0 = długość
 * nieznana (strumień kończy się dopiero po DCHK z payload_len == 0).
 * @param[in] start_offset Początkowy offset w bajtach (zwykle 0).
 * @return ASRC_TCP_OK, ASRC_TCP_ERR_ARG lub ASRC_TCP_ERR_STATE (gdy gniazdo
 * jest otwarte).
 */
asrc_tcp_err_t asrc_tcp_set_target(asrc_tcp_t src, const char *host,
                                   uint16_t port, uint32_t total_bytes,
                                   uint32_t start_offset);

/**
 * @brief Przerywa bieżące lub kolejne wywołanie open()/read() w czasie <=
 * poll_step_ms.
 *
 * Używane przy zatrzymaniu odtwarzania (STOP) lub zmianie utworu.
 * Flaga pozostaje aktywna do momentu wywołania asrc_tcp_clear_abort() lub
 * asrc_tcp_set_target().
 */
void asrc_tcp_abort(asrc_tcp_t src);

/**
 * @brief Czyści flagę przerwania ustawioną przez asrc_tcp_abort().
 */
void asrc_tcp_clear_abort(asrc_tcp_t src);

/**
 * @brief Przesuwa pozycję odczytu w strumieniu na nowy offset bajtowy.
 *
 * Czyści nieodczytane dane w buforze pośrednim, dzięki czemu kolejne wywołanie
 * ops->read() wyśle żądanie GCHK od `byte_offset`.
 *
 * @param[in] src         Uchwyt klienta.
 * @param[in] byte_offset Nowa pozycja w bajtach (musi być < total_bytes, jeśli
 * total_bytes > 0).
 * @return ASRC_TCP_OK lub kod błędu.
 */
asrc_tcp_err_t asrc_tcp_seek(asrc_tcp_t src, uint32_t byte_offset);

/* ============================================================================
 * Integracja z potokiem pipeline
 * ============================================================================
 */

/**
 * @brief Zwraca tablicę operacji źródła (open, read, close) dla modułu
 * pipeline.
 */
const pipeline_src_ops_t *asrc_tcp_get_ops(void);

/**
 * @brief Wypełnia konfigurację źródła pipeline dla surowego strumienia PCM.
 */
asrc_tcp_err_t asrc_tcp_fill_raw_pcm_cfg(asrc_tcp_t src, const char *name,
                                         const ai2s_audio_cfg_t *pcm_cfg,
                                         pipeline_src_cfg_t *out_cfg);

/**
 * @brief Wypełnia konfigurację źródła pipeline dla strumienia skompresowanego
 *        (FLAC / WAV / MP3 / AAC).
 */
asrc_tcp_err_t asrc_tcp_fill_compressed_cfg(asrc_tcp_t src, const char *name,
                                            adec_codec_t codec,
                                            pipeline_src_cfg_t *out_cfg);

/* ============================================================================
 * Diagnostyka
 * ============================================================================
 */

/**
 * @brief Zwraca migawkę liczników diagnostycznych klienta.
 */
asrc_tcp_diag_t asrc_tcp_get_diag(asrc_tcp_t src);

/**
 * @brief Zeruje liczniki diagnostyczne (bez zmiany stanu połączenia).
 */
void asrc_tcp_reset_diag(asrc_tcp_t src);

#ifdef __cplusplus
}
#endif

#endif /* ASRC_TCP_H */
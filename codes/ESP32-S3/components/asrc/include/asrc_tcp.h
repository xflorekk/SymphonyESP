/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file asrc_tcp.h
 * @brief Źródło strumienia audio przez gniazda BSD TCP (SERVER / CLIENT),
 *        zgodne z kontraktem pipeline_src_ops_t.
 */

#ifndef ASRC_TCP_H
#define ASRC_TCP_H

#include "pipeline.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Rozmiar statycznego bufora na strukturę asrc_tcp_s (sprawdzany
 * _Static_assert). */
#define ASRC_TCP_STORAGE_SIZE 256

/**
 * @brief Statyczna pamięć dla uchwytu asrc_tcp_t (bez alokacji na stercie).
 */
typedef struct {
  uint8_t _opaque[ASRC_TCP_STORAGE_SIZE];
} __attribute__((aligned(8))) asrc_tcp_handle_storage_t;

/** @brief Nieprzezroczysty uchwyt źródła TCP. */
typedef struct asrc_tcp_s *asrc_tcp_t;

typedef enum {
  ASRC_TCP_MODE_SERVER =
      0, /*!< ESP32 nasłuchuje (bind/listen/accept), PC się łączy. */
  ASRC_TCP_MODE_CLIENT, /*!< ESP32 łączy się z adresem hosta PC (connect). */
} asrc_tcp_mode_t;

typedef enum {
  ASRC_TCP_OK = 0,
  ASRC_TCP_ERR_INVALID_ARG = -1,
  ASRC_TCP_ERR_STATE = -2,
  ASRC_TCP_ERR_FAIL = -3,
} asrc_tcp_err_t;

typedef struct {
  asrc_tcp_mode_t mode; /*!< Tryb SERVER lub CLIENT. */
  char host[64]; /*!< Adres IPv4 / hostname PC (wymagany w MODE_CLIENT). */
  uint16_t port; /*!< Port TCP strumienia audio (np. 8000). */
  uint32_t connect_timeout_ms; /*!< Maks. czas oczekiwania na accept()/connect()
                                  (0 = 5000 ms). */
  uint32_t recv_timeout_ms;    /*!< Timeout pojedynczego recv() (0 = 200 ms). */
  size_t frame_align_bytes; /*!< Wyrównanie odczytu dla raw PCM (np. 4 lub 8 B;
                               0 = brak). */
} asrc_tcp_cfg_t;

typedef struct {
  uint64_t rx_bytes;    /*!< Łączna liczba odebranych bajtów. */
  uint32_t recv_calls;  /*!< Liczba wywołań ops->read(). */
  uint32_t timeout_cnt; /*!< Liczba chwilowych timeoutów recv
                           (EAGAIN/EWOULDBLOCK). */
  uint32_t err_cnt;     /*!< Liczba błędów gniazda. */
  bool is_open;         /*!< true między udanym ops->open() a ops->close(). */
  bool is_connected;    /*!< true po zestawieniu połączenia z peerem. */
} asrc_tcp_diag_t;

/**
 * @brief Inicjalizuje uchwyt asrc_tcp w statycznej pamięci aplikacji (bez
 * malloc).
 */
asrc_tcp_err_t asrc_tcp_init(asrc_tcp_handle_storage_t *storage,
                             const asrc_tcp_cfg_t *cfg, asrc_tcp_t *out);

/**
 * @brief Zamyka aktywne gniazda (jeśli otwarte) i zeruje strukturę.
 */
asrc_tcp_err_t asrc_tcp_destroy(asrc_tcp_t src);

/**
 * @brief Aktualizuje parametry połączenia (np. port/IP/wyrównanie z komendy
 * PC), gdy źródło nie jest aktualnie otwarte (!is_open).
 */
asrc_tcp_err_t asrc_tcp_reconfig(asrc_tcp_t src, const asrc_tcp_cfg_t *cfg);

/**
 * @brief Zwraca tabelę operacji (open / read / close) dla pipeline.
 */
const pipeline_src_ops_t *asrc_tcp_get_ops(void);

/**
 * @brief Wypełnia strukturę pipeline_src_cfg_t dla strumienia skompresowanego
 *        (WAV / MP3 / AAC / FLAC).
 */
asrc_tcp_err_t asrc_tcp_fill_compressed_cfg(asrc_tcp_t src, const char *name,
                                            adec_codec_t codec,
                                            pipeline_src_cfg_t *out_src_cfg);

/**
 * @brief Wypełnia strukturę pipeline_src_cfg_t dla surowego strumienia PCM.
 */
asrc_tcp_err_t asrc_tcp_fill_raw_pcm_cfg(asrc_tcp_t src, const char *name,
                                         const ai2s_audio_cfg_t *pcm_cfg,
                                         pipeline_src_cfg_t *out_src_cfg);

/**
 * @brief Zwraca kopię liczników diagnostycznych.
 */
asrc_tcp_diag_t asrc_tcp_get_diag(asrc_tcp_t src);

/**
 * @brief Zeruje liczniki diagnostyczne.
 */
asrc_tcp_err_t asrc_tcp_reset_diag(asrc_tcp_t src);

#ifdef __cplusplus
}
#endif

#endif /* ASRC_TCP_H */
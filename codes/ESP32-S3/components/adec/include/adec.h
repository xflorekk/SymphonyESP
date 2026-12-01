/**
 * @file adec.h
 * @brief Dekoder audio (MP3, AAC, FLAC, WAV, Opus).
 *
 * @details
 * Interfejs zaprojektowany pod bufor SPSC (abuf). Dekoder nie posiada
 * wewnętrznego bufora wyjściowego PCM. Dane są dekodowane bezpośrednio
 * do okna dostarczonego przez pipeline (zero-copy).
 */

#ifndef ADEC_H
#define ADEC_H

#include "adec_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief Uchwyt dekodera (opaque).
 */
typedef struct adec_s *adec_t;

/**
 * @brief Kody błędów dekodera.
 */
typedef enum {
  ADEC_OK = 0,                 /*!< Sukces. */
  ADEC_ERR_INVALID_ARG = -1,   /*!< Zły argument (NULL, zły rozmiar). */
  ADEC_ERR_NO_MEM = -2,        /*!< Brak pamięci (alokacja dekodera). */
  ADEC_ERR_NOT_SUPPORTED = -3, /*!< Kodek nieobsługiwany. */
  ADEC_ERR_DECODE = -4, /*!< Błąd wewnętrzny dekodera (uszkodzone dane). */
  ADEC_ERR_FORMAT_CHANGED =
      -5,                 /*!< Zmiana formatu (sample_rate/channels/bits). */
  ADEC_ERR_NO_SPACE = -6, /*!< Okno wyjściowe (out_cap) za małe, by pomieścić
                               całą ramkę. Pipeline musi zwolnić miejsce. */
} adec_err_t;

/**
 * @brief Obsługiwane kodeki.
 */
typedef enum {
  ADEC_CODEC_MP3 = 0,
  ADEC_CODEC_AAC,
  ADEC_CODEC_FLAC,
  ADEC_CODEC_WAV,
  ADEC_CODEC_OPUS,
} adec_codec_t;

/**
 * @brief Konfiguracja dekodera.
 */
typedef struct {
  adec_codec_t codec; /*!< Kodek do zdekodowania. */
} adec_cfg_t;

/**
 * @brief Informacje o zdekodowanym strumieniu PCM.
 */
typedef struct {
  uint32_t sample_rate; /*!< Częstotliwość próbkowania (np. 44100). */
  uint8_t channels;     /*!< Liczba kanałów (1 lub 2). */
  uint8_t bits;         /*!< Rozdzielczość (16, 24, 32). */
  uint32_t bitrate;     /*!< Bitrate w bps (0 jeśli nieznany). */
} adec_info_t;

/**
 * @brief Diagnostyka dekodera.
 */
typedef struct {
  uint32_t frames_decoded; /*!< Liczba zdekodowanych ramek. */
  uint32_t errors;         /*!< Liczba błędów dekodowania. */
  uint64_t bytes_in;       /*!< Łącznie skonsumowane bajty. */
  uint64_t bytes_out;      /*!< Łącznie wyprodukowane bajty PCM. */
} adec_diag_t;

/**
 * @brief Inicjalizacja globalna dekoderów Espressif.
 *
 * @note Musi być wywołane raz w app_main() przed pierwszym adec_create().
 */
void adec_init(void);

/**
 * @brief Tworzy dekoder.
 *
 * @param[in]  cfg Konfiguracja dekodera. Nie może być NULL.
 * @param[out] out Wskaźnik na uchwyt. Nie może być NULL.
 *                 Po sukcesie *out != NULL. Po błędzie *out == NULL.
 *
 * @return
 *      - ADEC_OK                — dekoder utworzony, *out ustawione
 *      - ADEC_ERR_INVALID_ARG   — cfg == NULL, out == NULL
 *      - ADEC_ERR_NOT_SUPPORTED — wybrany kodek nie jest obsługiwany
 *      - ADEC_ERR_NO_MEM        — alokacja się nie powiodła
 */
adec_err_t adec_create(const adec_cfg_t *cfg, adec_t *out);

/**
 * @brief Reinicjalizuje dekoder pod nowy kodek (BEZ ALOKACJI struktury).
 *
 * @param[in] dec Uchwyt. Nie może być NULL.
 * @param[in] cfg Nowa konfiguracja. Nie może być NULL.
 *
 * @return
 *      - ADEC_OK                — dekoder zreinicjalizowany
 *      - ADEC_ERR_INVALID_ARG   — złe argumenty
 *      - ADEC_ERR_NOT_SUPPORTED — wybrany kodek nie jest obsługiwany
 *      - ADEC_ERR_NO_MEM        — nie udało się otworzyć kontekstu dekodera
 *
 * @note Wewnętrznie zamyka i otwiera na nowo wewnętrzny kontekst dekodera
 *       Espressif, ale struktura struct adec_s pozostaje pod tym samym
 *       adresem w pamięci (zapobiega fragmentacji sterty).
 *
 * @pre
 *      - Brak dostępu współbieżnego. Wołający musi upewnić się, że
 *        Decode Task nie używa aktualnie dekodera (np. jest wstrzymany).
 */
adec_err_t adec_reinit(adec_t dec, const adec_cfg_t *cfg);

/**
 * @brief Niszczy dekoder.
 *
 * @param[in] dec Uchwyt. Nie może być NULL.
 * @return ADEC_OK lub ADEC_ERR_INVALID_ARG.
 */
adec_err_t adec_destroy(adec_t dec);

/**
 * @brief Dekoduje fragment danych (zero-copy).
 *
 * @param[in]  dec      Uchwyt. Nie może być NULL.
 * @param[in]  in       Wskaźnik na dane skompresowane.
 * @param[in]  in_len   Rozmiar danych wejściowych.
 * @param[in]  eos      Flaga End of stream.
 * @param[out] consumed Ile bajtów z `in` dekoder zużył.
 * @param[out] out      Wskaźnik na okno wyjściowe (z abuf_write_acquire).
 * @param[in]  out_cap  Rozmiar okna wyjściowego w bajtach.
 * @param[out] produced Ile bajtów PCM zostało wyprodukowane.
 * @param[out] new_info Wypełniane TYLKO gdy zwracany jest
 *                      ADEC_ERR_FORMAT_CHANGED.
 *
 * @return
 *      - ADEC_OK                 — sukces, dane przetworzone.
 *      - ADEC_ERR_INVALID_ARG    — złe argumenty.
 *      - ADEC_ERR_NO_SPACE       — out_cap jest za małe, by pomieścić całą
 *                                  ramkę. Dekoder nie zużył danych
 *                                  (consumed = 0). Pipeline musi zrobić
 *                                  abuf_wait_space() i spróbować ponownie.
 *      - ADEC_ERR_DECODE         — błąd (uszkodzony strumień).
 *      - ADEC_ERR_FORMAT_CHANGED — wykryto nowy format strumienia (new_info
 *                                  wypełnione). Pierwsza ramka w nowym
 *                                  formacie ZOSTAŁA JUŻ zdekodowana (*consumed
 *                                  i *produced są ważne). Pipeline musi
 *                                  najpierw zrekonfigurować buf_pcm i I2S,
 *                                  a następnie zatwierdzić *produced bajtów.
 *
 * @note WYMAGANIA CO DO out_cap: Pipeline MUSI zapewnić okno mieszczące całą
 *       ramkę po konwersji do 32-bit (np. 36 864 B dla FLAC 24-bit/48 kHz
 *       stereo lub 65 536 B dla 96 kHz).
 *
 * @note KONWERSJA 24-BIT: Jeśli dekoder zwróci 24 bity (3 bajty/próbka),
 *       funkcja automatycznie skonwertuje je do 32-bitowego kontenera (4
 *       bajty/próbka) wyrównanego do lewej (left-justified). Dzięki temu
 *       frame_size dla PCM wynosi 8 dla stereo i jest zgodny z I2S.
 */
adec_err_t adec_decode(adec_t dec, const void *in, size_t in_len, bool eos,
                       size_t *consumed, void *out, size_t out_cap,
                       size_t *produced, adec_info_t *new_info);

/**
 * @brief Resetuje stan dekodera.
 *
 * @param[in] dec Uchwyt. Nie może być NULL.
 * @return ADEC_OK lub ADEC_ERR_INVALID_ARG.
 *
 * @note Czyści bufor wewnętrzny dekodera (np. po błędzie lub przed nowym
 *       utworem), ale NIE zmienia wybranego kodeka. Nie zeruje diagnostyki.
 */
adec_err_t adec_reset(adec_t dec);

/**
 * @brief Pobiera informacje o aktualnym formacie audio.
 *
 * @param[in]  dec Uchwyt. Nie może być NULL.
 * @param[out] out Struktura do wypełnienia. Nie może być NULL.
 *
 * @return ADEC_OK lub ADEC_ERR_INVALID_ARG.
 *
 * @post
 *      - *out wypełnione aktualnymi wartościami: sample_rate, channels,
 *        bits, bitrate.
 *
 * @note To migawka. Przed zdekodowaniem pierwszej ramki pola są zerowe.
 * @note Zalecane po wystawieniu flagi o zmianie formatu (FORMAT_CHANGED).
 *       Sterujący pipeline odpowiedzialny jest za obsłużenie flagi i
 *       wykorzystanie adec_get_info w bezpiecznym momencie.
 */
adec_err_t adec_get_info(adec_t dec, adec_info_t *out);

/**
 * @brief Zwraca migawkę diagnostyki dekodera.
 *
 * @param[in]  dec Uchwyt. Nie może być NULL.
 * @param[out] out Struktura do wypełnienia. Nie może być NULL.
 *
 * @return ADEC_OK lub ADEC_ERR_INVALID_ARG.
 *
 * @post
 *      - *out wypełnione wartościami w chwili odczytu - migawka:
 *        bytes_in, bytes_out, errors, frames_decoded.
 *
 * @note To migawka — pola są czytane w różnych momentach i mogą być
 *       wewnętrznie niespójne. Dla diagnostyki to akceptowalne.
 */
adec_err_t adec_get_diag(adec_t dec, adec_diag_t *out);

/**
 * @brief Zeruje liczniki diagnostyczne.
 *
 * @param[in] dec Uchwyt. Nie może być NULL.
 *
 * @return ADEC_OK lub ADEC_ERR_INVALID_ARG.
 *
 * @pre
 *      - Zalecane przy zatrzymanych taskach, ale nie wymagane - najgorszym
 *        skutkiem wyścigu jest utrata pojedynczej aktualizacji licznika.
 *
 * @post
 *      - bytes_in = 0, bytes_out = 0, frames_decoded = 0, errors = 0.
 */
adec_err_t adec_reset_diag(adec_t dec);

/**
 * @brief Zamienia kod błędu na czytelny string.
 *
 * @param[in] err Kod błędu.
 *
 * @return Statyczny string, nigdy NULL. Dla nieznanych kodów zwraca "UNKNOWN".
 *
 * @note Wskazany string jest statyczny — nie zwalniaj go. Funkcja jest
 *       bezpieczna wątkowo (żadnej alokacji, żadnego stanu).
 */
const char *adec_err_to_str(adec_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* ADEC_H */
/**
 * @file pipeline.h
 * @brief Potok przetwarzania audio (IN -> DEC -> OUT) dla ESP32-S3.
 *
 * @details
 * Moduł zarządza 3-etapowym potokiem audio opartym o dwa bufory pierścieniowe
 * SPSC (abuf) w pamięci PSRAM oraz 4 statyczne taski FreeRTOS:
 *  - CTRL (CPU 0): maszyna stanów, kolejka komend API i obsługa zdarzeń,
 *  - IN   (CPU 0): pobieranie danych ze źródła (TCP, Net Radio, I2S DIN),
 *  - DEC  (CPU 1): dekodowanie strumienia zero-copy (adec) do buf_pcm,
 *  - OUT  (CPU 1): podawanie próbek PCM do sprzętu I2S TX (ai2s).
 *
 * Obsługiwane są dwa tryby przepływu danych:
 *  1. Strumień skompresowany (is_raw_pcm == false): IN -> buf_cmp -> DEC ->
 *     buf_pcm -> OUT.
 *  2. Strumień surowy PCM (is_raw_pcm == true, np. I2S DIN): IN -> buf_pcm ->
 *     OUT (etap DEC jest pomijany).
 */

#ifndef PIPELINE_H
#define PIPELINE_H

#include "abuf.h"
#include "adec.h"
#include "ai2s.h"
#include "pipeline_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief Uchwyt instancji potoku (opaque).
 *
 * Struktura zdefiniowana wyłącznie w pipeline_priv.h.
 */
typedef struct pipeline_s *pipeline_t;

/**
 * @brief Kody błędów API potoku.
 */
typedef enum {
  PIPE_OK = 0,               /*!< Sukces. */
  PIPE_ERR_INVALID_ARG = -1, /*!< Nieprawidłowy argument (NULL, zły zakres). */
  PIPE_ERR_NO_MEM = -2,  /*!< Brak pamięci RAM/PSRAM na bufory lub obiekty. */
  PIPE_ERR_STATE = -3,   /*!< Niedozwolona operacja w bieżącym stanie
                              (np. cmd_play przed pipeline_start). */
  PIPE_ERR_TIMEOUT = -4, /*!< Przekroczony czas oczekiwania (pełna kolejka
                              komend lub brak reakcji taska). */
  PIPE_ERR_FAIL = -5, /*!< Błąd wewnętrzny (np. błąd open() źródła lub
                           próba utworzenia drugiej instancji). */
} pipeline_err_t;

/**
 * @brief Stany maszyny stanów potoku.
 */
typedef enum {
  PIPE_STATE_STOPPED =
      0,                /*!< Silnik zatrzymany (przed start() lub po stop()). */
  PIPE_STATE_IDLE,      /*!< Silnik uruchomiony, brak aktywnego źródła. */
  PIPE_STATE_BUFFERING, /*!< Wstępne napełnianie bufora przed startem I2S. */
  PIPE_STATE_RUNNING,   /*!< Aktywne odtwarzanie audio. */
  PIPE_STATE_PAUSED,    /*!< Odtwarzanie wstrzymane (I2S wyłączone, bufory
                             zachowane — gotowe na szybkie wznowienie). */
  PIPE_STATE_ERROR,     /*!< Błąd krytyczny źródła lub dekodera (wyjście
                             przez cmd_stop lub kolejne cmd_play). */
} pipeline_state_t;

/**
 * @brief Typy zdarzeń zgłaszanych przez potok do aplikacji.
 */
typedef enum {
  PIPE_EVT_STATE_CHANGED = 0, /*!< Zmiana stanu maszyny stanów (state). */
  PIPE_EVT_FORMAT_CHANGED,    /*!< Wykryto nowy format audio (info). */
  PIPE_EVT_EOS,               /*!< Naturalne zakończenie odtwarzania utworu. */
  PIPE_EVT_ERROR,             /*!< Wystąpił błąd krytyczny (err). */
} pipeline_evt_type_t;

/**
 * @brief Dane zdarzenia przekazywane do callbacka aplikacji.
 */
typedef struct {
  pipeline_evt_type_t type; /*!< Typ zdarzenia. */
  pipeline_state_t state;   /*!< Bieżący stan potoku. */
  pipeline_err_t err;       /*!< Kod błędu (ważny dla PIPE_EVT_ERROR). */
  adec_info_t info;         /*!< Parametry strumienia (ważne dla
                                 PIPE_EVT_FORMAT_CHANGED). */
} pipeline_event_t;

/**
 * @brief Callback zdarzeń potoku (wywoływany z kontekstu ctrl_task).
 *
 * @note Callback nie może wywoływać synchronicznych funkcji sterujących
 *       potokiem (grozi zakleszczeniem ctrl_task). Powinien jedynie
 *       zaktualizować stan UI lub wysłać powiadomienie do innego zadania.
 */
typedef void (*pipeline_event_cb_t)(const pipeline_event_t *evt,
                                    void *user_ctx);

/**
 * @brief Interfejs dowolnego źródła danych w modelu pull (TCP, Radio, I2S DIN).
 */
typedef struct {
  /**
   * @brief Otwiera źródło danych (np. gniazdo TCP, strumień HTTP, I2S RX).
   * @param[in] ctx Kontekst źródła z pipeline_src_cfg_t.
   * @return true przy sukcesie, false przy błędzie otwarcia.
   */
  bool (*open)(void *ctx);

  /**
   * @brief Pobiera kolejną porcję danych bezpośrednio do bufora abuf
   * (zero-copy).
   *
   * @param[in]  ctx       Kontekst źródła.
   * @param[out] dst       Wskaźnik na wolne okno w buforze docelowym.
   * @param[in]  max_bytes Maksymalna liczba bajtów do wpisania. Dla źródeł
   *                       is_raw_pcm == true jest zawsze wielokrotnością
   *                       pcm_cfg.frame_size.
   * @param[out] out_bytes Liczba faktycznie zapisanych bajtów (0 przy braku
   *                       nowych danych lub EOS).
   * @param[out] eos       Ustawiane na true, gdy źródło osiągnęło koniec
   *                       strumienia (np. zamknięcie połączenia przez nadawcę).
   *
   * @return true przy poprawnym wykonaniu (również przy chwilowym braku danych
   *         i out_bytes == 0), false przy krytycznym błędzie odczytu.
   *
   * @note Funkcja powinna blokować co najwyżej kilkadziesiąt milisekund (np.
   *       SO_RCVTIMEO = 50 ms), aby nie opóźniać reakcji na
   * pipeline_cmd_stop().
   */
  bool (*read)(void *ctx, void *dst, size_t max_bytes, size_t *out_bytes,
               bool *eos);

  /**
   * @brief Zamyka źródło i zwalnia jego zasoby sesyjne.
   * @param[in] ctx Kontekst źródła.
   */
  void (*close)(void *ctx);
} pipeline_src_ops_t;

/**
 * @brief Deskryptor źródła przekazywany do pipeline_cmd_play().
 */
typedef struct {
  const char *name; /*!< Opcjonalna nazwa źródła do logów
                         (np. "tcp", "radio", "i2s_din"). */
  const pipeline_src_ops_t
      *ops;  /*!< Tabela operacji źródła (nie może być NULL). */
  void *ctx; /*!< Kontekst przekazywany do funkcji ops. */

  bool is_raw_pcm;          /*!< false = dane skompresowane -> buf_cmp -> adec,
                                 true  = gotowe ramki PCM -> prosto do buf_pcm. */
  adec_codec_t codec;       /*!< Kodek dla dekodera (używane gdy
                                 is_raw_pcm == false). */
  ai2s_audio_cfg_t pcm_cfg; /*!< Format PCM strumienia (wymagane wyłącznie
                                 gdy is_raw_pcm == true). */
} pipeline_src_cfg_t;

/**
 * @brief Konfiguracja przy tworzeniu instancji potoku.
 */
typedef struct {
  ai2s_cfg_t i2s_cfg;     /*!< Konfiguracja sprzętowa wyjścia I2S TX
                               (is_tx jest wymuszane na true). */
  size_t cmp_buf_bytes;   /*!< Pojemność buf_cmp w PSRAM w bajtach
                               (0 = PIPE_DEFAULT_CMP_BUF_BYTES). */
  size_t pcm_buf_bytes;   /*!< Pojemność buf_pcm w PSRAM w bajtach
                               (0 = PIPE_DEFAULT_PCM_BUF_BYTES). */
  size_t prebuffer_bytes; /*!< Próg wstępnego buforowania przed startem
                               odtwarzania (0 = PIPE_DEFAULT_PREBUF_BYTES). */
  pipeline_event_cb_t
      event_cb;         /*!< Opcjonalny callback zdarzeń (może być NULL). */
  void *event_user_ctx; /*!< Kontekst użytkownika dla event_cb. */
} pipeline_cfg_t;

/**
 * @brief Migawka diagnostyki całego potoku oraz podkomponentów.
 */
typedef struct {
  pipeline_state_t state; /*!< Bieżący stan maszyny stanów. */
  uint32_t tracks_played; /*!< Liczba uruchomionych źródeł / utworów. */
  uint32_t eos_cnt;       /*!< Liczba naturalnych zakończeń strumienia. */
  uint32_t src_err_cnt;   /*!< Liczba błędów zgłoszonych przez źródło. */
  uint32_t dec_err_cnt;   /*!< Liczba błędów zgłoszonych przez dekoder. */
  uint32_t pcm_underruns; /*!< Liczba chwilowych wyschnięć buf_pcm
                               w trakcie odtwarzania. */

  abuf_diag_t buf_cmp_diag; /*!< Migawka diagnostyki bufora skompresowanego. */
  abuf_diag_t buf_pcm_diag; /*!< Migawka diagnostyki bufora PCM. */
  adec_diag_t dec_diag;     /*!< Migawka diagnostyki dekodera. */
  ai2s_diag_t i2s_diag;     /*!< Migawka diagnostyki wyjścia I2S TX. */
} pipeline_diag_t;

/* ====================================================================
 * CYKL ŻYCIA SILNIKA POTOKU
 * ==================================================================== */

/**
 * @brief Tworzy instancję potoku i alokuje jego zasoby.
 *
 * @param[in]  cfg Konfiguracja potoku. Nie może być NULL (cfg->i2s_tx != NULL).
 * @param[out] out Wskaźnik na uchwyt. Nie może być NULL.
 *                 Po sukcesie *out != NULL, po błędzie *out == NULL.
 *
 * @return
 *      - PIPE_OK              — potok utworzony w stanie PIPE_STATE_STOPPED
 *      - PIPE_ERR_INVALID_ARG — cfg == NULL, out == NULL lub cfg->i2s_tx ==
 * NULL
 *      - PIPE_ERR_NO_MEM      — brak pamięci na bufory PSRAM lub obiekty
 * FreeRTOS
 *      - PIPE_ERR_FAIL        — próba utworzenia drugiej instancji potoku
 *                               (stosy tasków są statyczne)
 *
 * @post
 *      - buf_cmp, buf_pcm oraz seam_buf zaalokowane w PSRAM,
 *      - dekoder adec utworzony,
 *      - statyczne taski FreeRTOS utworzone i zaparkowane w stanie oczekiwania,
 *      - stan potoku == PIPE_STATE_STOPPED.
 *
 * @note Funkcja NIE uruchamia przetwarzania audio — należy następnie wywołać
 *       pipeline_start().
 */
pipeline_err_t pipeline_create(const pipeline_cfg_t *cfg, pipeline_t *out);

/**
 * @brief Zatrzymuje silnik (jeśli działa) i zwalnia wszystkie zasoby potoku.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @return
 *      - PIPE_OK              — zasoby zwolnione, uchwyt nieważny
 *      - PIPE_ERR_INVALID_ARG — p == NULL
 *      - PIPE_ERR_TIMEOUT     — taski nie zakończyły pracy w wyznaczonym czasie
 *
 * @note Nie niszczy uchwytu cfg->i2s_tx przekazanego z zewnątrz (jedynie
 *       go wyłącza przez ai2s_disable()).
 */
pipeline_err_t pipeline_destroy(pipeline_t p);

/**
 * @brief Uruchamia pętlę sterującą potoku (przejście STOPPED -> IDLE).
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @return
 *      - PIPE_OK              — silnik gotowy na komendy pipeline_cmd_*
 *      - PIPE_ERR_INVALID_ARG — p == NULL
 *      - PIPE_ERR_STATE       — silnik jest już uruchomiony
 *
 * @pre  Potok utworzony przez pipeline_create() i w stanie PIPE_STATE_STOPPED.
 * @post Stan potoku == PIPE_STATE_IDLE.
 */
pipeline_err_t pipeline_start(pipeline_t p);

/**
 * @brief Zatrzymuje bieżące odtwarzanie i usypia silnik (przejście -> STOPPED).
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @return
 *      - PIPE_OK              — odtwarzanie zatrzymane, bufory wyczyszczone
 *      - PIPE_ERR_INVALID_ARG — p == NULL
 *      - PIPE_ERR_TIMEOUT     — przekroczono czas parkowania tasków
 *
 * @post
 *      - Aktywne źródło zamknięte (ops->close),
 *      - wyjście I2S TX wyłączone (ai2s_disable),
 *      - stan potoku == PIPE_STATE_STOPPED.
 */
pipeline_err_t pipeline_stop(pipeline_t p);

/* ====================================================================
 * KOMENDY STEROWANIA STRUMIENIEM AUDIO
 * ==================================================================== */

/**
 * @brief Uruchamia odtwarzanie z podanego źródła (TCP, Net Radio, I2S DIN).
 *
 * @details
 * Jeśli potok aktualnie odtwarza inne źródło lub jest wstrzymany (PAUSED),
 * komenda najpierw bezpiecznie zatrzymuje poprzedni strumień, zamyka stare
 * źródło, czyści bufory buf_cmp i buf_pcm oraz resetuje dekoder, a następnie
 * otwiera nowe źródło i rozpoczyna buforowanie.
 *
 * @param[in] p   Uchwyt potoku. Nie może być NULL.
 * @param[in] src Konfiguracja źródła. Nie może być NULL (src->ops != NULL,
 *                src->ops->read != NULL).
 *
 * @return
 *      - PIPE_OK              — nowe źródło otwarte, trwa
 * buforowanie/odtwarzanie
 *      - PIPE_ERR_INVALID_ARG — p == NULL, src == NULL lub niekompletne ops
 *      - PIPE_ERR_STATE       — silnik jest zatrzymany (PIPE_STATE_STOPPED)
 *      - PIPE_ERR_TIMEOUT     — kolejka komend jest pełna
 *      - PIPE_ERR_FAIL        — nie udało się otworzyć źródła (ops->open)
 *                               lub zrekonfigurować kodeka/I2S
 *
 * @pre  Silnik uruchomiony (pipeline_start() zostało wywołane).
 * @post Stan potoku przechodzi w PIPE_STATE_BUFFERING, a po zgromadzeniu
 *       prebuffer_bytes (lub EOS) w PIPE_STATE_RUNNING.
 */
pipeline_err_t pipeline_cmd_play(pipeline_t p, const pipeline_src_cfg_t *src);

/**
 * @brief Wstrzymuje odtwarzanie (zachowuje zawartość buforów w PSRAM).
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @return
 *      - PIPE_OK              — odtwarzanie wstrzymane
 *      - PIPE_ERR_INVALID_ARG — p == NULL
 *      - PIPE_ERR_STATE       — potok nie jest w stanie RUNNING ani BUFFERING
 *      - PIPE_ERR_TIMEOUT     — kolejka komend jest pełna
 *
 * @post Taski IN/DEC/OUT zaparkowane, ai2s_disable() wywołane, dane w buf_cmp
 *       i buf_pcm zachowane, stan == PIPE_STATE_PAUSED.
 */
pipeline_err_t pipeline_cmd_pause(pipeline_t p);

/**
 * @brief Wznawia odtwarzanie wstrzymane przez pipeline_cmd_pause().
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @return
 *      - PIPE_OK              — odtwarzanie wznowione
 *      - PIPE_ERR_INVALID_ARG — p == NULL
 *      - PIPE_ERR_STATE       — potok nie jest w stanie PIPE_STATE_PAUSED
 *      - PIPE_ERR_TIMEOUT     — kolejka komend jest pełna
 *
 * @post Wyjście I2S TX ponownie włączone, taski wznowione, stan ==
 *       PIPE_STATE_RUNNING.
 */
pipeline_err_t pipeline_cmd_resume(pipeline_t p);

/**
 * @brief Zatrzymuje bieżący strumień audio i wraca do gotowości (IDLE).
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 *
 * @return
 *      - PIPE_OK              — strumień zatrzymany, bufory wyczyszczone
 *      - PIPE_ERR_INVALID_ARG — p == NULL
 *      - PIPE_ERR_STATE       — silnik jest zatrzymany (PIPE_STATE_STOPPED)
 *      - PIPE_ERR_TIMEOUT     — kolejka komend jest pełna
 *
 * @post
 *      - Taski IN/DEC/OUT zaparkowane,
 *      - aktywne źródło zamknięte (ops->close),
 *      - buf_cmp i buf_pcm opróżnione (abuf_flush),
 *      - wyjście I2S TX wyłączone (ai2s_disable),
 *      - stan potoku == PIPE_STATE_IDLE (gotowy na kolejne cmd_play).
 */
pipeline_err_t pipeline_cmd_stop(pipeline_t p);

/* ====================================================================
 * INTROSPEKCJA I DIAGNOSTYKA
 * ==================================================================== */

/**
 * @brief Zwraca bieżący stan maszyny stanów potoku (odczyt atomowy,
 * non-blocking).
 *
 * @param[in] p Uchwyt potoku.
 * @return Bieżący stan lub PIPE_STATE_STOPPED gdy p == NULL.
 */
pipeline_state_t pipeline_get_state(pipeline_t p);

/**
 * @brief Pobiera parametry audio aktualnie odtwarzanego strumienia.
 *
 * @param[in]  p   Uchwyt potoku. Nie może być NULL.
 * @param[out] out Struktura do wypełnienia (sample_rate, channels, bits).
 *
 * @return PIPE_OK lub PIPE_ERR_INVALID_ARG.
 */
pipeline_err_t pipeline_get_info(pipeline_t p, adec_info_t *out);

/**
 * @brief Pobiera zbiorczą migawkę diagnostyki potoku i podkomponentów.
 *
 * @param[in]  p   Uchwyt potoku. Nie może być NULL.
 * @param[out] out Struktura diagnostyczna do wypełnienia. Nie może być NULL.
 *
 * @return PIPE_OK lub PIPE_ERR_INVALID_ARG.
 */
pipeline_err_t pipeline_get_diag(pipeline_t p, pipeline_diag_t *out);

/**
 * @brief Zeruje liczniki diagnostyczne potoku oraz podkomponentów.
 *
 * @param[in] p Uchwyt potoku. Nie może być NULL.
 * @return PIPE_OK lub PIPE_ERR_INVALID_ARG.
 */
pipeline_err_t pipeline_reset_diag(pipeline_t p);

/**
 * @brief Zamienia kod błędu potoku na czytelny string.
 */
const char *pipeline_err_to_str(pipeline_err_t err);

/**
 * @brief Zamienia stan potoku na czytelny string.
 */
const char *pipeline_state_to_str(pipeline_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* PIPELINE_H */
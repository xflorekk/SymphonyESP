/**
 * @file pipeline_priv.h
 * @brief Prywatne struktury i kontrakty wewnętrzne komponentu pipeline.
 *
 * @details
 * Plik znajduje się poza katalogiem include/ (PRIV_INCLUDE_DIRS "."),
 * dzięki czemu pozostaje całkowicie niewidoczny dla modułów zewnętrznych.
 *
 * Architektura komunikacji wewnątrz komponentu:
 *  - Z góry w dół (CTRL -> IN / DEC / OUT): wywołania funkcyjne
 *    pipe_*_start(), pipe_stages_stop_all(), pipe_stages_shutdown()
 *    hermetyzujące synchronizację na grupie zdarzeń (stage_eg).
 *  - Z dołu do góry (IN / DEC / OUT -> CTRL): pojedynczy callback
 *    p->on_stage_evt(p, &evt), przez który etapy robocze zgłaszają
 *    zdarzenia asynchroniczne bez znajomości kolejki komend kontrolera.
 */

#ifndef PIPELINE_PRIV_H
#define PIPELINE_PRIV_H

#include "pipeline.h"

#include <esp_heap_caps.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ====================================================================
 * 1. Zdarzenia zgłaszane przez etapy robocze do kontrolera (on_stage_evt)
 * ==================================================================== */

typedef enum {
  PIPE_STAGE_EVT_PREBUF_DONE =
      0, /*!< IN: zgromadzono prebuffer_bytes lub EOS. */
  PIPE_STAGE_EVT_FORMAT_CHANGED, /*!< DEC: wykryto nowe parametry PCM. */
  PIPE_STAGE_EVT_PLAYBACK_DONE,  /*!< OUT: opróżniono buf_pcm po EOS. */
  PIPE_STAGE_EVT_SRC_ERROR,      /*!< IN: błąd krytyczny odczytu ze źródła. */
  PIPE_STAGE_EVT_DEC_ERROR,      /*!< DEC: błąd krytyczny dekodera audio. */
} pipe_stage_evt_type_t;

typedef struct {
  pipe_stage_evt_type_t type; /*!< Typ zdarzenia z etapu roboczego. */
  adec_info_t info;   /*!< Nowy format (dla PIPE_STAGE_EVT_FORMAT_CHANGED). */
  pipeline_err_t err; /*!< Kod błędu (dla *_ERROR). */
} pipe_stage_evt_t;

/**
 * @brief Callback rejestrowany przez pipeline.c (ctrl_task).
 *
 * @param[in] p   Uchwyt potoku.
 * @param[in] evt Wskaźnik na opis zdarzenia. Nie może być NULL.
 *
 * @note Wywoływany z kontekstu wątków roboczych (IN / DEC / OUT).
 *       Implementacja w pipeline.c jedynie kolejkuje zdarzenie dla ctrl_task
 *       i natychmiast wraca, unikając zakleszczeń.
 */
typedef void (*pipe_stage_evt_cb_t)(pipeline_t p, const pipe_stage_evt_t *evt);

/* ====================================================================
 * 2. Główna struktura kontrolna potoku (internal SRAM)
 * ==================================================================== */

struct pipeline_s {
  /* Konfiguracja użytkownika */
  size_t cmp_buf_bytes;
  size_t pcm_buf_bytes;
  size_t prebuffer_bytes;
  pipeline_event_cb_t event_cb;
  void *event_user_ctx;

  /* Zasoby przetwarzania audio (tworzone i niszczone przez pipeline) */
  ai2s_t i2s_tx;  /*!< Wyjście sprzętowe I2S TX. */
  abuf_t buf_cmp; /*!< Bufor danych skompresowanych (PSRAM). */
  abuf_t buf_pcm; /*!< Bufor zdekodowanych próbek PCM (PSRAM). */
  adec_t dec;     /*!< Instancja dekodera audio. */
  uint8_t
      *seam_buf; /*!< Bufor sklejania granicy pierścienia buf_cmp (PSRAM). */

  /* Kontekst aktywnego strumienia (modyfikowany wyłącznie przez ctrl_task) */
  pipeline_src_cfg_t cur_src;
  bool src_opened;
  adec_info_t cur_info;

  /* Flagi przepływu danych między etapami IN -> DEC -> OUT */
  _Atomic pipeline_state_t state;
  _Atomic bool input_eos;  /*!< IN zakończył pobieranie danych ze źródła. */
  _Atomic bool decode_eos; /*!< DEC wypchnął ostatnią ramkę do buf_pcm. */
  _Atomic bool
      prebuf_ready; /*!< Osiągnięto próg prebuffer_bytes lub input_eos. */

  /* Liczniki diagnostyczne potoku */
  uint32_t tracks_played;         /*!< Aktualizowane wyłącznie w ctrl_task. */
  uint32_t eos_cnt;               /*!< Aktualizowane wyłącznie w ctrl_task. */
  uint32_t src_err_cnt;           /*!< Aktualizowane wyłącznie w ctrl_task. */
  uint32_t dec_err_cnt;           /*!< Aktualizowane wyłącznie w ctrl_task. */
  _Atomic uint32_t pcm_underruns; /*!< Aktualizowane przez output_task. */

  /* Callback zwrotny z etapów roboczych do ctrl_task */
  pipe_stage_evt_cb_t on_stage_evt;

  /* Prymitywy FreeRTOS */
  SemaphoreHandle_t api_mutex; /*!< Serializuje równoległe wywołania API. */
  SemaphoreHandle_t
      cmd_ack_sem;         /*!< Potwierdzenie wykonania komendy z ctrl_task. */
  QueueHandle_t msg_queue; /*!< Kolejka poleceń i zdarzeń dla ctrl_task. */
  EventGroupHandle_t stage_eg; /*!< Grupa zdarzeń synchronizująca IN/DEC/OUT. */

  TaskHandle_t ctrl_task_h;
  TaskHandle_t in_task_h;
  TaskHandle_t dec_task_h;
  TaskHandle_t out_task_h;
};

/* ====================================================================
 * 3. Kontrakt etapów roboczych (implementowane w pipeline_in/dec/out.c)
 * ==================================================================== */

/**
 * @brief Funkcje wejścia statycznych tasków roboczych FreeRTOS.
 * @param[in] arg Wskaźnik na instancję potoku (pipeline_t).
 */
void pipe_in_task(void *arg);
void pipe_dec_task(void *arg);
void pipe_out_task(void *arg);

/**
 * @brief Uruchamia etap IN (pobieranie danych ze źródła do abuf).
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Etap IN jest zaparkowany, cur_src jest poprawnie otwarte.
 * @post Etap IN rozpoczyna cykliczny odczyt ze źródła.
 */
void pipe_in_start(pipeline_t p);

/**
 * @brief Uruchamia etap DEC (dekodowanie buf_cmp -> buf_pcm).
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Etap DEC jest zaparkowany, cur_src.is_raw_pcm == false.
 * @post Etap DEC rozpoczyna dekodowanie strumienia z buf_cmp.
 */
void pipe_dec_start(pipeline_t p);

/**
 * @brief Uruchamia etap OUT (wysyłanie ramek PCM z buf_pcm do ai2s_tx).
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Etap OUT jest zaparkowany, ai2s_tx jest włączone.
 * @post Etap OUT rozpoczyna podawanie próbek PCM do sprzętu I2S.
 */
void pipe_out_start(pipeline_t p);

/**
 * @brief Równolegle zatrzymuje i parkuje wszystkie trzy etapy (IN, DEC, OUT).
 *
 * @param[in] p          Uchwyt potoku.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na potwierdzenie ACK
 *                       ze wszystkich trzech tasków.
 * @return true, jeśli wszystkie trzy etapy potwierdziły zaparkowanie;
 *         false w przypadku przekroczenia czasu oczekiwania.
 *
 * @post Po zwróceniu true żaden z tasków roboczych nie korzysta z buf_cmp,
 *       buf_pcm, dec, i2s_tx ani cur_src — można je bezpiecznie wyczyścić
 *       i zrekonfigurować.
 */
bool pipe_stages_stop_all(pipeline_t p, uint32_t timeout_ms);

/**
 * @brief Chwilowo wstrzymuje sam etap OUT na czas rekonfiguracji I2S w locie.
 *
 * @param[in] p          Uchwyt potoku.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na zaparkowanie OUT.
 * @return true, jeśli etap OUT wstrzymał zapisy do ai2s_tx.
 *
 * @note Wywoływane wyłącznie przez pipeline_dec.c przy obsłudze
 *       ADEC_ERR_FORMAT_CHANGED przed wywołaniem ai2s_disable()/reconfig().
 */
bool pipe_out_hold(pipeline_t p, uint32_t timeout_ms);

/**
 * @brief Zwalnia wstrzymanie etapu OUT po zakończeniu rekonfiguracji I2S.
 *
 * @param[in] p Uchwyt potoku.
 * @pre  Wcześniej wywołano pipe_out_hold(), a ai2s_tx jest ponownie włączone.
 */
void pipe_out_release(pipeline_t p);

/**
 * @brief Trwale kończy pętle wszystkich trzech statycznych tasków roboczych
 *        przed zwolnieniem zasobów w pipeline_destroy().
 *
 * @param[in] p          Uchwyt potoku.
 * @param[in] timeout_ms Maksymalny czas oczekiwania na wyjście tasków.
 * @return true, jeśli wszystkie trzy taski zakończyły działanie.
 */
bool pipe_stages_shutdown(pipeline_t p, uint32_t timeout_ms);

#endif /* PIPELINE_PRIV_H */
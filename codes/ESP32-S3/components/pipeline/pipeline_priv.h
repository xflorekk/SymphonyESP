/**
 * @file pipeline_priv.h
 * @brief Prywatne struktury i kontrakty wewnętrzne komponentu pipeline.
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
 * 1. Bity synchronizacji etapów w p->stage_eg (EventGroup)
 * ==================================================================== */

/* Zezwolenia na pracę ustawiane przez funkcje pipe_*_start() */
#define PIPE_BIT_IN_RUN (1U << 0)
#define PIPE_BIT_DEC_RUN (1U << 1)
#define PIPE_BIT_OUT_RUN (1U << 2)
#define PIPE_BIT_SHUTDOWN (1U << 3) /* Trwałe wyjście z pętli tasków */

/* Potwierdzenia zaparkowania zgłaszane przez poszczególne etapy */
#define PIPE_BIT_IN_ACK_STOP (1U << 4)
#define PIPE_BIT_DEC_ACK_STOP (1U << 5)
#define PIPE_BIT_OUT_ACK_STOP (1U << 6)
#define PIPE_BITS_ALL_STOPPED                                                  \
  (PIPE_BIT_IN_ACK_STOP | PIPE_BIT_DEC_ACK_STOP | PIPE_BIT_OUT_ACK_STOP)

/* Potwierdzenia trwałego zakończenia pracy przed vTaskDelete(NULL) */
#define PIPE_BIT_IN_ACK_EXIT (1U << 7)
#define PIPE_BIT_DEC_ACK_EXIT (1U << 8)
#define PIPE_BIT_OUT_ACK_EXIT (1U << 9)
#define PIPE_BITS_ALL_EXITED                                                   \
  (PIPE_BIT_IN_ACK_EXIT | PIPE_BIT_DEC_ACK_EXIT | PIPE_BIT_OUT_ACK_EXIT)

/* ====================================================================
 * 2. Zdarzenia zgłaszane przez etapy robocze do kontrolera (on_stage_evt)
 * ==================================================================== */

typedef enum {
  PIPE_STAGE_EVT_PREBUF_DONE =
      0, /*!< IN: zgromadzono prebuffer_bytes lub EOS. */
  PIPE_STAGE_EVT_FORMAT_CHANGED, /*!< OUT: zastosowano nowe parametry PCM. */
  PIPE_STAGE_EVT_PLAYBACK_DONE,  /*!< OUT: opróżniono buf_pcm po EOS. */
  PIPE_STAGE_EVT_SRC_ERROR,      /*!< IN: błąd krytyczny odczytu ze źródła. */
  PIPE_STAGE_EVT_DEC_ERROR,      /*!< DEC: błąd krytyczny dekodera audio. */
} pipe_stage_evt_type_t;

typedef struct {
  pipe_stage_evt_type_t type; /*!< Typ zdarzenia z etapu roboczego. */
  adec_info_t info;   /*!< Nowy format (dla PIPE_STAGE_EVT_FORMAT_CHANGED). */
  pipeline_err_t err; /*!< Kod błędu (dla *_ERROR). */
} pipe_stage_evt_t;

typedef void (*pipe_stage_evt_cb_t)(pipeline_t p, const pipe_stage_evt_t *evt);

/* ====================================================================
 * 3. Główna struktura kontrolna potoku (internal SRAM)
 * ==================================================================== */

struct pipeline_s {
  /* Konfiguracja użytkownika */
  size_t cmp_buf_bytes;
  size_t pcm_buf_bytes;
  size_t prebuffer_bytes;
  pipeline_event_cb_t event_cb;
  void *event_user_ctx;

  /* Zasoby przetwarzania audio */
  ai2s_t i2s_tx;        /*!< Wyjście sprzętowe I2S TX. */
  abuf_t buf_cmp;       /*!< Bufor danych skompresowanych (PSRAM). */
  abuf_t buf_pcm;       /*!< Bufor zdekodowanych próbek PCM (PSRAM). */
  adec_t dec;           /*!< Instancja dekodera audio. */
  uint8_t *seam_buf;    /*!< Sklejanie ramki na granicy buf_cmp (PSRAM). */
  uint8_t *fmt_pcm_buf; /*!< Pierwsza ramka PCM przy zmianie formatu (PSRAM). */

  /* Kontekst aktywnego strumienia (modyfikowany wyłącznie przez ctrl_task) */
  pipeline_src_cfg_t cur_src;
  bool src_opened;
  adec_info_t cur_info;

  /* Flagi przepływu danych między etapami IN -> DEC -> OUT */
  _Atomic pipeline_state_t state;
  _Atomic bool input_eos;    /*!< IN zakończył pobieranie danych ze źródła. */
  _Atomic bool decode_eos;   /*!< DEC wypchnął ostatnią ramkę do buf_pcm. */
  _Atomic bool prebuf_ready; /*!< Osiągnięto próg prebuffer_bytes lub EOS. */

  /* Przekazanie zmiany formatu z DEC do OUT (zapisuje DEC, konsumuje OUT) */
  _Atomic bool fmt_change_pending;
  adec_info_t pending_fmt_info;
  size_t pending_fmt_bytes;
  bool pending_fmt_ok;

  /* Liczniki diagnostyczne potoku */
  uint32_t tracks_played;
  uint32_t eos_cnt;
  uint32_t src_err_cnt;
  uint32_t dec_err_cnt;
  _Atomic uint32_t pcm_underruns;

  /* Callback zwrotny z etapów roboczych do ctrl_task */
  pipe_stage_evt_cb_t on_stage_evt;

  /* Prymitywy FreeRTOS */
  SemaphoreHandle_t api_mutex;
  SemaphoreHandle_t cmd_ack_sem;
  SemaphoreHandle_t
      fmt_ack_sem; /*!< Potwierdzenie rekonfiguracji OUT -> DEC. */
  QueueHandle_t msg_queue;
  EventGroupHandle_t stage_eg;

  TaskHandle_t ctrl_task_h;
  TaskHandle_t in_task_h;
  TaskHandle_t dec_task_h;
  TaskHandle_t out_task_h;
};

/* ====================================================================
 * 4. Kontrakt etapów roboczych (pipeline_in/dec/out.c)
 * ==================================================================== */

void pipe_in_task(void *arg);
void pipe_dec_task(void *arg);
void pipe_out_task(void *arg);

void pipe_in_start(pipeline_t p);
void pipe_in_stop_req(pipeline_t p);

void pipe_dec_start(pipeline_t p);
void pipe_dec_stop_req(pipeline_t p);

void pipe_out_start(pipeline_t p);
void pipe_out_stop_req(pipeline_t p);

bool pipe_stages_stop_all(pipeline_t p, uint32_t timeout_ms);
bool pipe_stages_shutdown(pipeline_t p, uint32_t timeout_ms);

#endif /* PIPELINE_PRIV_H */
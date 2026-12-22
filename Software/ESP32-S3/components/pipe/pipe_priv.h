/**
 * @file pipe_priv.h
 * @brief Prywatne struktury i kontrakty wewnętrzne komponentu PIPE.
 */

#ifndef PIPE_PRIV_H
#define PIPE_PRIV_H

#include "pipe.h"

#include <esp_heap_caps.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ====================================================================
 * 1. Bity synchronizacji etapów w p->stage_eg (EventGroup)
 * ==================================================================== */

#define PIPE_BIT_IN_RUN (1U << 0)
#define PIPE_BIT_DEC_RUN (1U << 1)
#define PIPE_BIT_OUT_RUN (1U << 2)
#define PIPE_BIT_SHUTDOWN (1U << 3)

#define PIPE_BIT_IN_ACK_STOP (1U << 4)
#define PIPE_BIT_DEC_ACK_STOP (1U << 5)
#define PIPE_BIT_OUT_ACK_STOP (1U << 6)
#define PIPE_BITS_ALL_STOPPED                                                  \
  (PIPE_BIT_IN_ACK_STOP | PIPE_BIT_DEC_ACK_STOP | PIPE_BIT_OUT_ACK_STOP)

#define PIPE_BIT_IN_ACK_EXIT (1U << 7)
#define PIPE_BIT_DEC_ACK_EXIT (1U << 8)
#define PIPE_BIT_OUT_ACK_EXIT (1U << 9)
#define PIPE_BITS_ALL_EXITED                                                   \
  (PIPE_BIT_IN_ACK_EXIT | PIPE_BIT_DEC_ACK_EXIT | PIPE_BIT_OUT_ACK_EXIT)

/* ====================================================================
 * 2. Wewnętrzny kontrakt źródła danych dla etapu IN
 * ==================================================================== */

typedef struct {
  bool (*open)(void *ctx);
  bool (*read)(void *ctx, void *dst, size_t max_len, size_t *out_got,
               bool *out_eos);
  void (*close)(void *ctx);
} pipe_src_ops_t;

typedef struct {
  pipe_src_id_t id;
  const char *name;
  const pipe_src_ops_t *ops;
  void *ctx;
  adec_codec_t codec;
  bool codec_auto;
  bool is_raw_pcm;
  ai2s_audio_cfg_t pcm_cfg;
} pipe_active_src_t;

/* ====================================================================
 * 3. Zdarzenia zgłaszane przez etapy robocze do kontrolera
 * ==================================================================== */

typedef enum {
  PIPE_STAGE_EVT_PREBUF_DONE = 0,
  PIPE_STAGE_EVT_FORMAT_CHANGED,
  PIPE_STAGE_EVT_PLAYBACK_DONE,
  PIPE_STAGE_EVT_SRC_ERROR,
  PIPE_STAGE_EVT_DEC_ERROR,
} pipe_stage_evt_type_t;

typedef struct {
  pipe_stage_evt_type_t type;
  adec_info_t info;
  pipe_err_t err;
} pipe_stage_evt_t;

typedef void (*pipe_stage_evt_cb_t)(pipe_t p, const pipe_stage_evt_t *evt);

/* ====================================================================
 * 4. Główna struktura kontrolna potoku (umieszczana w pipe_handle_storage_t)
 * ==================================================================== */

struct pipe_s {
  uint32_t magic;

  /* Pożyczone uchwyty komponentów zewnętrznych */
  ai2s_t i2s_tx;
  adec_t dec;
  abuf_t buf_cmp;
  abuf_t buf_pcm;

  /* Pożyczone uchwyty źródeł wejściowych */
  asrc_tcp_t src_tcp;
  asrc_radio_t src_radio;
  ai2s_t i2s_rx;

  /* Parametry buforowania i powiadomień */
  size_t cmp_buf_bytes;
  size_t pcm_buf_bytes;
  size_t prebuffer_bytes;
  pipe_on_evt_cb_t on_evt;
  void *user_ctx;

  /* Bufory pomocnicze alokowane w PSRAM */
  uint8_t *seam_buf;
  uint8_t *fmt_pcm_buf;

  /* Kontekst aktywnego strumienia */
  pipe_active_src_t cur_src;
  _Atomic bool src_open_req; /*!< Żądanie asynchronicznego open() w pipe_in */
  _Atomic bool src_is_open;  /*!< Źródło otwarte (wymaga close()) */
  adec_info_t cur_info;

  /* Flagi przepływu danych między etapami IN -> DEC -> OUT */
  _Atomic pipe_state_t state;
  _Atomic bool input_eos;
  _Atomic bool decode_eos;
  _Atomic bool prebuf_ready;
  atomic_uint_fast32_t session_id;
  pipe_err_t sync_cmd_res;

  /* Przekazanie zmiany formatu z DEC do OUT */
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
  SemaphoreHandle_t fmt_ack_sem;
  QueueHandle_t msg_queue;
  EventGroupHandle_t stage_eg;

  TaskHandle_t ctrl_task_h;
  TaskHandle_t in_task_h;
  TaskHandle_t dec_task_h;
  TaskHandle_t out_task_h;

  /* Statyczne TCB i stosy tasków wewnątrz pipe_handle_storage_t */
  StaticTask_t ctrl_tcb;
  StaticTask_t in_tcb;
  StaticTask_t dec_tcb;
  StaticTask_t out_tcb;

  StackType_t ctrl_stack[PIPE_CTRL_TASK_STACK / sizeof(StackType_t)];
  StackType_t in_stack[PIPE_IN_TASK_STACK / sizeof(StackType_t)];
  StackType_t dec_stack[PIPE_DEC_TASK_STACK / sizeof(StackType_t)];
  StackType_t out_stack[PIPE_OUT_TASK_STACK / sizeof(StackType_t)];
};

/* ====================================================================
 * 5. Kontrakt etapów roboczych (pipe_in.c / pipe_dec.c / pipe_out.c)
 * ==================================================================== */

void pipe_in_task(void *arg);
void pipe_dec_task(void *arg);
void pipe_out_task(void *arg);

void pipe_in_start(pipe_t p);
void pipe_in_stop_req(pipe_t p);

void pipe_dec_start(pipe_t p);
void pipe_dec_stop_req(pipe_t p);

void pipe_out_start(pipe_t p);
void pipe_out_stop_req(pipe_t p);

bool pipe_stages_stop_all(pipe_t p, uint32_t timeout_ms);
bool pipe_stages_shutdown(pipe_t p, uint32_t timeout_ms);

#endif /* PIPE_PRIV_H */
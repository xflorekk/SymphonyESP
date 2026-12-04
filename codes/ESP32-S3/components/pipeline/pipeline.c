/**
 * @file pipeline.c
 * @brief Implementacja publicznego API oraz kontrolera (ctrl_task) potoku
 * audio.
 */

#include "pipeline_priv.h"
#include <string.h>

/* ====================================================================
 * 1. Prywatne definicje kolejki kontrolera (niewidoczne poza pipeline.c)
 * ==================================================================== */

typedef enum {
  PIPE_MSG_ENGINE_START = 0,
  PIPE_MSG_ENGINE_STOP,
  PIPE_MSG_ENGINE_DESTROY,
  PIPE_MSG_CMD_PLAY,
  PIPE_MSG_CMD_PAUSE,
  PIPE_MSG_CMD_RESUME,
  PIPE_MSG_CMD_STOP,

  PIPE_MSG_EVT_PREBUF_DONE,
  PIPE_MSG_EVT_FORMAT_CHANGED,
  PIPE_MSG_EVT_PLAYBACK_DONE,
  PIPE_MSG_EVT_SRC_ERROR,
  PIPE_MSG_EVT_DEC_ERROR,
} pipe_msg_type_t;

typedef struct {
  pipe_msg_type_t type;
  pipeline_src_cfg_t src;
  adec_info_t info;
  pipeline_err_t err;
  pipeline_err_t *out_err;
} pipe_msg_t;

/* ====================================================================
 * 2. Zasoby statyczne dla 4 tasków FreeRTOS (internal SRAM)
 * ==================================================================== */

#define PIPE_STAGE_CTRL_TIMEOUT_MS 500U
#define PIPE_API_CMD_TIMEOUT_MS 1000U

static _Atomic bool s_instance_active = false;

static StaticTask_t s_ctrl_tcb;
static StaticTask_t s_in_tcb;
static StaticTask_t s_dec_tcb;
static StaticTask_t s_out_tcb;

static DRAM_ATTR StackType_t
    s_ctrl_stack[PIPE_CTRL_TASK_STACK / sizeof(StackType_t)];
static DRAM_ATTR StackType_t
    s_in_stack[PIPE_IN_TASK_STACK / sizeof(StackType_t)];
static DRAM_ATTR StackType_t
    s_dec_stack[PIPE_DEC_TASK_STACK / sizeof(StackType_t)];
static DRAM_ATTR StackType_t
    s_out_stack[PIPE_OUT_TASK_STACK / sizeof(StackType_t)];

/* ====================================================================
 * 3. Funkcje pomocnicze emisji zdarzeń i zmiany stanów
 * ==================================================================== */

static void emit_app_event(pipeline_t p, pipeline_evt_type_t type,
                           pipeline_err_t err, const adec_info_t *info) {
  if (!p->event_cb) {
    return;
  }

  pipeline_event_t evt = {
      .type = type,
      .state = atomic_load(&p->state),
      .err = err,
  };
  if (info) {
    evt.info = *info;
  }

  p->event_cb(&evt, p->event_user_ctx);
}

static void set_pipeline_state(pipeline_t p, pipeline_state_t new_state) {
  pipeline_state_t old_state = atomic_exchange(&p->state, new_state);
  if (old_state != new_state) {
    PIPE_LOGI("State: %s -> %s", pipeline_state_to_str(old_state),
              pipeline_state_to_str(new_state));
    emit_app_event(p, PIPE_EVT_STATE_CHANGED, PIPE_OK, &p->cur_info);
  }
}

static void stage_evt_cb(pipeline_t p, const pipe_stage_evt_t *evt) {
  if (!p || !evt || !p->msg_queue) {
    return;
  }

  pipe_msg_t msg = {0};
  msg.err = evt->err;
  msg.info = evt->info;

  switch (evt->type) {
  case PIPE_STAGE_EVT_PREBUF_DONE:
    msg.type = PIPE_MSG_EVT_PREBUF_DONE;
    break;
  case PIPE_STAGE_EVT_FORMAT_CHANGED:
    msg.type = PIPE_MSG_EVT_FORMAT_CHANGED;
    break;
  case PIPE_STAGE_EVT_PLAYBACK_DONE:
    msg.type = PIPE_MSG_EVT_PLAYBACK_DONE;
    break;
  case PIPE_STAGE_EVT_SRC_ERROR:
    msg.type = PIPE_MSG_EVT_SRC_ERROR;
    break;
  case PIPE_STAGE_EVT_DEC_ERROR:
    msg.type = PIPE_MSG_EVT_DEC_ERROR;
    break;
  default:
    return;
  }

  if (xQueueSend(p->msg_queue, &msg, pdMS_TO_TICKS(50)) != pdTRUE) {
    PIPE_LOGE("msg_queue full, dropped stage event %d", (int)evt->type);
  }
}

static bool validate_raw_pcm_cfg(const ai2s_audio_cfg_t *cfg) {
  if (!cfg || cfg->rate == 0) {
    return false;
  }
  if (cfg->bits != 16 && cfg->bits != 24 && cfg->bits != 32) {
    return false;
  }
  if (cfg->mode != 1 && cfg->mode != 2) {
    return false;
  }
  uint8_t container_bytes = (cfg->bits == 16) ? 2 : 4;
  return (cfg->frame_size == (uint8_t)(container_bytes * cfg->mode));
}

/* ====================================================================
 * 4. Obsługa komend i zdarzeń wewnątrz ctrl_task
 * ==================================================================== */

static void cleanup_active_stream(pipeline_t p) {
  bool all_parked = pipe_stages_stop_all(p, PIPE_STAGE_CTRL_TIMEOUT_MS);
  if (!all_parked) {
    PIPE_LOGW("Timeout while parking worker stages — waiting for driver exit");
    all_parked = pipe_stages_stop_all(p, 1200U);
  }

  if (p->src_opened) {
    if (p->cur_src.ops && p->cur_src.ops->close) {
      p->cur_src.ops->close(p->cur_src.ctx);
    }
    p->src_opened = false;
  }

  if (all_parked) {
    ai2s_disable(p->i2s_tx);
    abuf_flush(p->buf_cmp);
    abuf_flush(p->buf_pcm);
  } else {
    PIPE_LOGE("Worker stage still blocked in driver — skipping disable/flush");
  }

  atomic_store(&p->input_eos, false);
  atomic_store(&p->decode_eos, false);
  atomic_store(&p->prebuf_ready, false);
  atomic_store(&p->fmt_change_pending, false);
  p->pending_fmt_bytes = 0;
  p->pending_fmt_ok = false;
  memset(&p->cur_src, 0, sizeof(p->cur_src));
  memset(&p->cur_info, 0, sizeof(p->cur_info));
}

static pipeline_err_t handle_cmd_play(pipeline_t p,
                                      const pipeline_src_cfg_t *src) {
  pipeline_state_t st = atomic_load(&p->state);
  if (st == PIPE_STATE_STOPPED) {
    return PIPE_ERR_STATE;
  }

  cleanup_active_stream(p);

  p->cur_src = *src;

  if (src->is_raw_pcm) {
    abuf_cfg_t pcm_bcfg = {
        .mem = ABUF_MEM_PSRAM,
        .capacity_bytes = p->pcm_buf_bytes,
        .frame_size = src->pcm_cfg.frame_size,
    };
    if (abuf_reinit(p->buf_pcm, &pcm_bcfg) != ABUF_OK) {
      PIPE_LOGE("buf_pcm reinit failed for raw PCM (frame_size=%u)",
                src->pcm_cfg.frame_size);
      set_pipeline_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }

    if (ai2s_reconfig(p->i2s_tx, &src->pcm_cfg) != AI2S_OK) {
      PIPE_LOGE("ai2s_reconfig failed for raw PCM");
      set_pipeline_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }

    p->cur_info.sample_rate = src->pcm_cfg.rate;
    p->cur_info.channels = src->pcm_cfg.mode;
    p->cur_info.bits = src->pcm_cfg.bits;
  } else {
    adec_cfg_t dec_cfg = {
        .codec = src->codec,
    };
    if (adec_reinit(p->dec, &dec_cfg) != ADEC_OK) {
      PIPE_LOGE("adec_reinit failed for codec %d", (int)src->codec);
      set_pipeline_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }
  }

  if (src->ops->open && !src->ops->open(src->ctx)) {
    PIPE_LOGE("Failed to open source '%s'", src->name ? src->name : "unnamed");
    memset(&p->cur_src, 0, sizeof(p->cur_src));
    set_pipeline_state(p, PIPE_STATE_IDLE);
    return PIPE_ERR_FAIL;
  }
  p->src_opened = true;
  p->tracks_played++;

  PIPE_LOGI("Playing source '%s' (%s)", src->name ? src->name : "unnamed",
            src->is_raw_pcm ? "raw PCM" : "compressed");

  set_pipeline_state(p, PIPE_STATE_BUFFERING);
  pipe_in_start(p);

  return PIPE_OK;
}

static pipeline_err_t handle_cmd_pause(pipeline_t p) {
  pipeline_state_t st = atomic_load(&p->state);
  if (st != PIPE_STATE_RUNNING && st != PIPE_STATE_BUFFERING) {
    return PIPE_ERR_STATE;
  }

  if (!pipe_stages_stop_all(p, PIPE_STAGE_CTRL_TIMEOUT_MS)) {
    return PIPE_ERR_TIMEOUT;
  }

  ai2s_disable(p->i2s_tx);
  set_pipeline_state(p, PIPE_STATE_PAUSED);
  return PIPE_OK;
}

static pipeline_err_t handle_cmd_resume(pipeline_t p) {
  if (atomic_load(&p->state) != PIPE_STATE_PAUSED) {
    return PIPE_ERR_STATE;
  }

  bool in_eos = atomic_load(&p->input_eos);
  bool dec_eos = atomic_load(&p->decode_eos);
  bool prebuf_done = atomic_load(&p->prebuf_ready);

  if (prebuf_done) {
    if (p->cur_src.is_raw_pcm || p->cur_info.sample_rate > 0U) {
      if (ai2s_enable(p->i2s_tx) != AI2S_OK) {
        return PIPE_ERR_FAIL;
      }
    }
    if (!in_eos) {
      pipe_in_start(p);
    }
    pipe_out_start(p);
    if (!p->cur_src.is_raw_pcm && !dec_eos) {
      pipe_dec_start(p);
    }
    set_pipeline_state(p, PIPE_STATE_RUNNING);
  } else {
    if (!in_eos) {
      pipe_in_start(p);
    }
    set_pipeline_state(p, PIPE_STATE_BUFFERING);
  }

  return PIPE_OK;
}

static pipeline_err_t handle_cmd_stop(pipeline_t p) {
  pipeline_state_t st = atomic_load(&p->state);
  if (st == PIPE_STATE_STOPPED) {
    return PIPE_ERR_STATE;
  }
  if (st == PIPE_STATE_IDLE) {
    return PIPE_OK;
  }

  cleanup_active_stream(p);
  set_pipeline_state(p, PIPE_STATE_IDLE);
  return PIPE_OK;
}

static void handle_evt_prebuf_done(pipeline_t p) {
  if (atomic_load(&p->state) != PIPE_STATE_BUFFERING) {
    return;
  }

  if (p->cur_src.is_raw_pcm) {
    if (ai2s_enable(p->i2s_tx) != AI2S_OK) {
      PIPE_LOGE("Failed to enable I2S TX for raw PCM");
      cleanup_active_stream(p);
      set_pipeline_state(p, PIPE_STATE_ERROR);
      emit_app_event(p, PIPE_EVT_ERROR, PIPE_ERR_FAIL, NULL);
      return;
    }
    pipe_out_start(p);
  } else {
    pipe_out_start(p);
    if (!atomic_load(&p->decode_eos)) {
      pipe_dec_start(p);
    }
  }

  set_pipeline_state(p, PIPE_STATE_RUNNING);
}

static void handle_evt_playback_done(pipeline_t p) {
  if (atomic_load(&p->state) != PIPE_STATE_RUNNING) {
    return;
  }

  cleanup_active_stream(p);
  p->eos_cnt++;
  set_pipeline_state(p, PIPE_STATE_IDLE);
  emit_app_event(p, PIPE_EVT_EOS, PIPE_OK, NULL);
}

static void handle_evt_error(pipeline_t p, pipeline_err_t err,
                             bool is_decode_err) {
  pipeline_state_t st = atomic_load(&p->state);
  if (st != PIPE_STATE_BUFFERING && st != PIPE_STATE_RUNNING) {
    return;
  }

  cleanup_active_stream(p);
  if (is_decode_err) {
    p->dec_err_cnt++;
  } else {
    p->src_err_cnt++;
  }

  pipeline_err_t reported_err = (err != PIPE_OK) ? err : PIPE_ERR_FAIL;
  set_pipeline_state(p, PIPE_STATE_ERROR);
  emit_app_event(p, PIPE_EVT_ERROR, reported_err, NULL);
}

/* ====================================================================
 * 5. Główna pętla kontrolera (ctrl_task na CPU 0)
 * ==================================================================== */

static void pipe_ctrl_task(void *arg) {
  pipeline_t p = (pipeline_t)arg;
  pipe_msg_t msg;

  while (true) {
    if (xQueueReceive(p->msg_queue, &msg, portMAX_DELAY) != pdTRUE) {
      continue;
    }

    pipeline_err_t res = PIPE_OK;
    bool is_sync_cmd = false;

    switch (msg.type) {
    case PIPE_MSG_ENGINE_START:
      is_sync_cmd = true;
      if (atomic_load(&p->state) != PIPE_STATE_STOPPED) {
        res = PIPE_ERR_STATE;
      } else {
        set_pipeline_state(p, PIPE_STATE_IDLE);
      }
      break;

    case PIPE_MSG_ENGINE_STOP:
      is_sync_cmd = true;
      if (atomic_load(&p->state) != PIPE_STATE_STOPPED) {
        cleanup_active_stream(p);
        set_pipeline_state(p, PIPE_STATE_STOPPED);
      }
      break;

    case PIPE_MSG_ENGINE_DESTROY:
      cleanup_active_stream(p);
      atomic_store(&p->state, PIPE_STATE_STOPPED);
      if (!pipe_stages_shutdown(p, PIPE_STAGE_CTRL_TIMEOUT_MS)) {
        PIPE_LOGE("Worker tasks did not exit cleanly before destroy");
        res = PIPE_ERR_TIMEOUT;
      }
      if (msg.out_err) {
        *msg.out_err = res;
      }
      xSemaphoreGive(p->cmd_ack_sem);
      vTaskDelete(NULL);
      return;

    case PIPE_MSG_CMD_PLAY:
      is_sync_cmd = true;
      res = handle_cmd_play(p, &msg.src);
      break;

    case PIPE_MSG_CMD_PAUSE:
      is_sync_cmd = true;
      res = handle_cmd_pause(p);
      break;

    case PIPE_MSG_CMD_RESUME:
      is_sync_cmd = true;
      res = handle_cmd_resume(p);
      break;

    case PIPE_MSG_CMD_STOP:
      is_sync_cmd = true;
      res = handle_cmd_stop(p);
      break;

    case PIPE_MSG_EVT_PREBUF_DONE:
      handle_evt_prebuf_done(p);
      break;

    case PIPE_MSG_EVT_FORMAT_CHANGED:
      p->cur_info = msg.info;
      emit_app_event(p, PIPE_EVT_FORMAT_CHANGED, PIPE_OK, &p->cur_info);
      break;

    case PIPE_MSG_EVT_PLAYBACK_DONE:
      handle_evt_playback_done(p);
      break;

    case PIPE_MSG_EVT_SRC_ERROR:
      handle_evt_error(p, msg.err, false);
      break;

    case PIPE_MSG_EVT_DEC_ERROR:
      handle_evt_error(p, msg.err, true);
      break;
    }

    if (is_sync_cmd) {
      if (msg.out_err) {
        *msg.out_err = res;
      }
      xSemaphoreGive(p->cmd_ack_sem);
    }
  }
}

static pipeline_err_t send_sync_cmd(pipeline_t p, pipe_msg_t *msg) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }

  if (xSemaphoreTake(p->api_mutex, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }

  xSemaphoreTake(p->cmd_ack_sem, 0);

  pipeline_err_t cmd_res = PIPE_ERR_FAIL;
  msg->out_err = &cmd_res;

  if (xQueueSend(p->msg_queue, msg, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    xSemaphoreGive(p->api_mutex);
    return PIPE_ERR_TIMEOUT;
  }

  if (xSemaphoreTake(p->cmd_ack_sem, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    xSemaphoreGive(p->api_mutex);
    return PIPE_ERR_TIMEOUT;
  }

  xSemaphoreGive(p->api_mutex);
  return cmd_res;
}

/* ====================================================================
 * 6. Publiczne API z pipeline.h
 * ==================================================================== */

pipeline_err_t pipeline_create(const pipeline_cfg_t *cfg, pipeline_t *out) {
  if (out) {
    *out = NULL;
  }
  if (!cfg || !out) {
    return PIPE_ERR_INVALID_ARG;
  }

  if (cfg->pcm_buf_bytes < (PIPE_MAX_PCM_FRAME_BYTES * 2U)) {
    PIPE_LOGE("pcm_buf_bytes (%u) must be >= %u", (unsigned)cfg->pcm_buf_bytes,
              (unsigned)(PIPE_MAX_PCM_FRAME_BYTES * 2U));
    return PIPE_ERR_INVALID_ARG;
  }

  bool expected = false;
  if (!atomic_compare_exchange_strong(&s_instance_active, &expected, true)) {
    PIPE_LOGE("Pipeline instance already exists (static task stacks)");
    return PIPE_ERR_FAIL;
  }

  struct pipeline_s *p =
      heap_caps_calloc(1, sizeof(*p), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!p) {
    atomic_store(&s_instance_active, false);
    return PIPE_ERR_NO_MEM;
  }

  p->cmp_buf_bytes =
      cfg->cmp_buf_bytes ? cfg->cmp_buf_bytes : PIPE_DEFAULT_CMP_BUF_BYTES;
  p->pcm_buf_bytes =
      cfg->pcm_buf_bytes ? cfg->pcm_buf_bytes : PIPE_DEFAULT_PCM_BUF_BYTES;
  p->prebuffer_bytes =
      cfg->prebuffer_bytes ? cfg->prebuffer_bytes : PIPE_DEFAULT_PREBUF_BYTES;
  if (p->prebuffer_bytes > p->cmp_buf_bytes) {
    p->prebuffer_bytes = p->cmp_buf_bytes / 2;
  }

  p->event_cb = cfg->event_cb;
  p->event_user_ctx = cfg->event_user_ctx;
  p->on_stage_evt = stage_evt_cb;
  atomic_init(&p->state, PIPE_STATE_STOPPED);
  atomic_init(&p->input_eos, false);
  atomic_init(&p->decode_eos, false);
  atomic_init(&p->prebuf_ready, false);
  atomic_init(&p->fmt_change_pending, false);
  atomic_init(&p->pcm_underruns, 0);

  // 1. Wyjście sprzętowe I2S TX
  ai2s_cfg_t i2s_cfg = cfg->i2s_cfg;
  i2s_cfg.is_tx = true;
  ai2s_err_t i2s_err = ai2s_create(&i2s_cfg, &p->i2s_tx);
  if (i2s_err != AI2S_OK) {
    pipeline_destroy(p);
    return (i2s_err == AI2S_ERR_INVALID_ARG) ? PIPE_ERR_INVALID_ARG
                                             : PIPE_ERR_NO_MEM;
  }

  // 2. Bufory pierścieniowe w PSRAM
  abuf_cfg_t cmp_bcfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = p->cmp_buf_bytes,
      .frame_size = 1,
  };
  if (abuf_create(&cmp_bcfg, &p->buf_cmp) != ABUF_OK) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  abuf_cfg_t pcm_bcfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = p->pcm_buf_bytes,
      .frame_size = i2s_cfg.audio_cfg.frame_size,
  };
  if (abuf_create(&pcm_bcfg, &p->buf_pcm) != ABUF_OK) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  // 3. Bufory pomocnicze w PSRAM (seam_buf oraz fmt_pcm_buf)
  p->seam_buf = heap_caps_malloc(PIPE_SEAM_BUF_BYTES,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p->seam_buf) {
    p->seam_buf = heap_caps_malloc(PIPE_SEAM_BUF_BYTES, MALLOC_CAP_DEFAULT);
  }
  if (!p->seam_buf) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  p->fmt_pcm_buf = heap_caps_malloc(PIPE_MAX_PCM_FRAME_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p->fmt_pcm_buf) {
    p->fmt_pcm_buf =
        heap_caps_malloc(PIPE_MAX_PCM_FRAME_BYTES, MALLOC_CAP_DEFAULT);
  }
  if (!p->fmt_pcm_buf) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  // 4. Instancja dekodera audio
  adec_cfg_t dec_cfg = {.codec = ADEC_CODEC_WAV};
  if (adec_create(&dec_cfg, &p->dec) != ADEC_OK) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  // 5. Prymitywy FreeRTOS
  p->api_mutex = xSemaphoreCreateMutex();
  p->cmd_ack_sem = xSemaphoreCreateBinary();
  p->fmt_ack_sem = xSemaphoreCreateBinary();
  p->msg_queue = xQueueCreate(PIPE_CMD_QUEUE_LEN, sizeof(pipe_msg_t));
  p->stage_eg = xEventGroupCreate();

  if (!p->api_mutex || !p->cmd_ack_sem || !p->fmt_ack_sem || !p->msg_queue ||
      !p->stage_eg) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  // 6. Statyczne taski FreeRTOS
  p->in_task_h = xTaskCreateStaticPinnedToCore(
      pipe_in_task, "pipe_in", PIPE_IN_TASK_STACK / sizeof(StackType_t), p,
      PIPE_IN_TASK_PRIO, s_in_stack, &s_in_tcb, PIPE_IN_TASK_CORE);

  p->dec_task_h = xTaskCreateStaticPinnedToCore(
      pipe_dec_task, "pipe_dec", PIPE_DEC_TASK_STACK / sizeof(StackType_t), p,
      PIPE_DEC_TASK_PRIO, s_dec_stack, &s_dec_tcb, PIPE_DEC_TASK_CORE);

  p->out_task_h = xTaskCreateStaticPinnedToCore(
      pipe_out_task, "pipe_out", PIPE_OUT_TASK_STACK / sizeof(StackType_t), p,
      PIPE_OUT_TASK_PRIO, s_out_stack, &s_out_tcb, PIPE_OUT_TASK_CORE);

  p->ctrl_task_h = xTaskCreateStaticPinnedToCore(
      pipe_ctrl_task, "pipe_ctrl", PIPE_CTRL_TASK_STACK / sizeof(StackType_t),
      p, PIPE_CTRL_TASK_PRIO, s_ctrl_stack, &s_ctrl_tcb, PIPE_CTRL_TASK_CORE);

  if (!p->in_task_h || !p->dec_task_h || !p->out_task_h || !p->ctrl_task_h) {
    pipeline_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  *out = p;
  return PIPE_OK;
}

pipeline_err_t pipeline_destroy(pipeline_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }

  if (p->ctrl_task_h && p->msg_queue && p->cmd_ack_sem) {
    pipe_msg_t msg = {.type = PIPE_MSG_ENGINE_DESTROY};
    pipeline_err_t destroy_res = PIPE_OK;
    msg.out_err = &destroy_res;

    if (xQueueSend(p->msg_queue, &msg,
                   pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) != pdTRUE) {
      PIPE_LOGE("Destroy command queue timeout — aborting free to prevent UAF");
      return PIPE_ERR_TIMEOUT;
    }

    if (xSemaphoreTake(p->cmd_ack_sem,
                       pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS +
                                     PIPE_STAGE_CTRL_TIMEOUT_MS)) != pdTRUE ||
        destroy_res != PIPE_OK) {
      PIPE_LOGE("Worker tasks still running — aborting free to prevent UAF");
      return PIPE_ERR_TIMEOUT;
    }

    vTaskDelay(pdMS_TO_TICKS(15));
    p->ctrl_task_h = NULL;
    p->in_task_h = NULL;
    p->dec_task_h = NULL;
    p->out_task_h = NULL;
  }

  if (p->msg_queue) {
    vQueueDelete(p->msg_queue);
  }
  if (p->stage_eg) {
    vEventGroupDelete(p->stage_eg);
  }
  if (p->api_mutex) {
    vSemaphoreDelete(p->api_mutex);
  }
  if (p->cmd_ack_sem) {
    vSemaphoreDelete(p->cmd_ack_sem);
  }
  if (p->fmt_ack_sem) {
    vSemaphoreDelete(p->fmt_ack_sem);
  }
  if (p->dec) {
    adec_destroy(p->dec);
  }
  if (p->buf_cmp) {
    abuf_destroy(p->buf_cmp);
  }
  if (p->buf_pcm) {
    abuf_destroy(p->buf_pcm);
  }
  if (p->seam_buf) {
    heap_caps_free(p->seam_buf);
  }
  if (p->fmt_pcm_buf) {
    heap_caps_free(p->fmt_pcm_buf);
  }
  if (p->i2s_tx) {
    ai2s_destroy(p->i2s_tx);
  }

  heap_caps_free(p);
  atomic_store(&s_instance_active, false);
  return PIPE_OK;
}

pipeline_err_t pipeline_start(pipeline_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_ENGINE_START};
  return send_sync_cmd(p, &msg);
}

pipeline_err_t pipeline_stop(pipeline_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_ENGINE_STOP};
  return send_sync_cmd(p, &msg);
}

pipeline_err_t pipeline_cmd_play(pipeline_t p, const pipeline_src_cfg_t *src) {
  if (!p || !src || !src->ops || !src->ops->read) {
    return PIPE_ERR_INVALID_ARG;
  }
  if (src->is_raw_pcm && !validate_raw_pcm_cfg(&src->pcm_cfg)) {
    return PIPE_ERR_INVALID_ARG;
  }

  pipe_msg_t msg = {
      .type = PIPE_MSG_CMD_PLAY,
      .src = *src,
  };
  return send_sync_cmd(p, &msg);
}

pipeline_err_t pipeline_cmd_pause(pipeline_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_CMD_PAUSE};
  return send_sync_cmd(p, &msg);
}

pipeline_err_t pipeline_cmd_resume(pipeline_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_CMD_RESUME};
  return send_sync_cmd(p, &msg);
}

pipeline_err_t pipeline_cmd_stop(pipeline_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_CMD_STOP};
  return send_sync_cmd(p, &msg);
}

pipeline_state_t pipeline_get_state(pipeline_t p) {
  if (!p) {
    return PIPE_STATE_STOPPED;
  }
  return atomic_load(&p->state);
}

pipeline_err_t pipeline_get_info(pipeline_t p, adec_info_t *out) {
  if (!p || !out) {
    return PIPE_ERR_INVALID_ARG;
  }
  *out = p->cur_info;
  return PIPE_OK;
}

pipeline_err_t pipeline_get_diag(pipeline_t p, pipeline_diag_t *out) {
  if (!p || !out) {
    return PIPE_ERR_INVALID_ARG;
  }

  memset(out, 0, sizeof(*out));
  out->state = atomic_load(&p->state);
  out->tracks_played = p->tracks_played;
  out->eos_cnt = p->eos_cnt;
  out->src_err_cnt = p->src_err_cnt;
  out->dec_err_cnt = p->dec_err_cnt;
  out->pcm_underruns = atomic_load(&p->pcm_underruns);

  abuf_get_diag(p->buf_cmp, &out->buf_cmp_diag);
  abuf_get_diag(p->buf_pcm, &out->buf_pcm_diag);
  adec_get_diag(p->dec, &out->dec_diag);
  ai2s_get_diag(p->i2s_tx, &out->i2s_diag);

  return PIPE_OK;
}

pipeline_err_t pipeline_reset_diag(pipeline_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }

  p->tracks_played = 0;
  p->eos_cnt = 0;
  p->src_err_cnt = 0;
  p->dec_err_cnt = 0;
  atomic_store(&p->pcm_underruns, 0);

  abuf_reset_diag(p->buf_cmp);
  abuf_reset_diag(p->buf_pcm);
  adec_reset_diag(p->dec);
  ai2s_reset_diag(p->i2s_tx);

  return PIPE_OK;
}

const char *pipeline_err_to_str(pipeline_err_t err) {
  switch (err) {
  case PIPE_OK:
    return "OK";
  case PIPE_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case PIPE_ERR_NO_MEM:
    return "NO_MEM";
  case PIPE_ERR_STATE:
    return "STATE";
  case PIPE_ERR_TIMEOUT:
    return "TIMEOUT";
  case PIPE_ERR_FAIL:
    return "FAIL";
  default:
    return "UNKNOWN";
  }
}

const char *pipeline_state_to_str(pipeline_state_t state) {
  switch (state) {
  case PIPE_STATE_STOPPED:
    return "STOPPED";
  case PIPE_STATE_IDLE:
    return "IDLE";
  case PIPE_STATE_BUFFERING:
    return "BUFFERING";
  case PIPE_STATE_RUNNING:
    return "RUNNING";
  case PIPE_STATE_PAUSED:
    return "PAUSED";
  case PIPE_STATE_ERROR:
    return "ERROR";
  default:
    return "UNKNOWN";
  }
}
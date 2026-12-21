/**
 * @file pipe_ctrl.c
 * @brief Implementacja publicznego API oraz kontrolera (ctrl_task) komponentu
 *        PIPE.
 */

#include "asrc_radio.h"
#include "asrc_tcp.h"
#include "pipe.h"
#include "pipe_priv.h"

#include <esp_memory_utils.h>
#include <string.h>

#define PIPE_CTX_MAGIC 0x50495045UL /* "PIPE" */

_Static_assert(sizeof(struct pipe_s) <= sizeof(pipe_handle_storage_t),
               "PIPE_STORAGE_SIZE is too small for struct pipe_s");

/* ====================================================================
 * 1. Prywatne definicje kolejki kontrolera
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
  PIPE_MSG_EVT_META_CHANGED,
  PIPE_MSG_EVT_PLAYBACK_DONE,
  PIPE_MSG_EVT_SRC_ERROR,
  PIPE_MSG_EVT_DEC_ERROR,
} pipe_msg_type_t;

typedef struct {
  pipe_msg_type_t type;
  uint32_t session_id;
  pipe_src_cfg_t src_cfg;
  adec_info_t info;
  pipe_meta_t meta;
  pipe_err_t err;
  pipe_err_t *out_err;
} pipe_msg_t;

/* ====================================================================
 * 2. Adaptery źródeł wejściowych (TCP Stream oraz opcjonalnie I2S RX)
 * ==================================================================== */

static bool tcp_adapter_open(void *ctx) {
  const asrc_tcp_ops_t *ops = asrc_tcp_get_ops();
  return (ops && ops->open) ? ops->open(ctx) : false;
}

static bool tcp_adapter_read(void *ctx, void *dst, size_t max_len,
                             size_t *out_got, bool *out_eos) {
  const asrc_tcp_ops_t *ops = asrc_tcp_get_ops();
  return (ops && ops->read) ? ops->read(ctx, dst, max_len, out_got, out_eos)
                            : false;
}

static void tcp_adapter_close(void *ctx) {
  const asrc_tcp_ops_t *ops = asrc_tcp_get_ops();
  if (ops && ops->close) {
    ops->close(ctx);
  }
}

static const pipe_src_ops_t s_tcp_adapter_ops = {
    .open = tcp_adapter_open,
    .read = tcp_adapter_read,
    .close = tcp_adapter_close,
};

static bool i2s_rx_adapter_open(void *ctx) {
  return (ai2s_enable((ai2s_t)ctx) == AI2S_OK);
}

static bool i2s_rx_adapter_read(void *ctx, void *dst, size_t max_len,
                                size_t *out_got, bool *out_eos) {
  if (out_eos) {
    *out_eos = false;
  }
  return (ai2s_read((ai2s_t)ctx, dst, max_len, out_got) == AI2S_OK);
}

static void i2s_rx_adapter_close(void *ctx) { (void)ai2s_disable((ai2s_t)ctx); }

static const pipe_src_ops_t s_i2s_rx_adapter_ops = {
    .open = i2s_rx_adapter_open,
    .read = i2s_rx_adapter_read,
    .close = i2s_rx_adapter_close,
};

static bool radio_adapter_open(void *ctx) {
  const asrc_radio_ops_t *ops = asrc_radio_get_ops();
  return (ops && ops->open) ? ops->open(ctx) : false;
}

static bool radio_adapter_read(void *ctx, void *dst, size_t max_len,
                               size_t *out_got, bool *out_eos) {
  const asrc_radio_ops_t *ops = asrc_radio_get_ops();
  return (ops && ops->read) ? ops->read(ctx, dst, max_len, out_got, out_eos)
                            : false;
}

static void radio_adapter_close(void *ctx) {
  const asrc_radio_ops_t *ops = asrc_radio_get_ops();
  if (ops && ops->close) {
    ops->close(ctx);
  }
}

static const pipe_src_ops_t s_radio_adapter_ops = {
    .open = radio_adapter_open,
    .read = radio_adapter_read,
    .close = radio_adapter_close,
};

static inline bool is_valid_pipe(const struct pipe_s *p) {
  return (p != NULL && p->magic == PIPE_CTX_MAGIC);
}

static void radio_meta_cb(void *ctx, const asrc_radio_meta_t *meta) {
  pipe_t p = (pipe_t)ctx;
  if (!is_valid_pipe(p) || !meta || !p->msg_queue) {
    return;
  }

  pipe_msg_t msg = {0};
  msg.type = PIPE_MSG_EVT_META_CHANGED;
  msg.session_id = atomic_load(&p->session_id);
  msg.meta.mask = meta->mask;
  memcpy(msg.meta.title, meta->title, sizeof(msg.meta.title));
  msg.meta.title[sizeof(msg.meta.title) - 1U] = '\0';
  memcpy(msg.meta.artist, meta->artist, sizeof(msg.meta.artist));
  msg.meta.artist[sizeof(msg.meta.artist) - 1U] = '\0';

  if (xQueueSend(p->msg_queue, &msg, 0) != pdTRUE) {
    PIPE_LOGW("msg_queue full, dropped radio metadata event");
  }
}

/* ====================================================================
 * 3. Funkcje pomocnicze walidacji, emisji zdarzeń i zmiany stanów
 * ==================================================================== */

static void emit_app_event(pipe_t p, pipe_evt_id_t id, pipe_err_t err,
                           const adec_info_t *info) {
  if (!p->on_evt) {
    return;
  }

  pipe_evt_t evt = {
      .id = id,
      .state = atomic_load(&p->state),
      .err = err,
  };
  if (info) {
    evt.info = *info;
  }

  p->on_evt(p->user_ctx, &evt);
}

static void set_pipe_state(pipe_t p, pipe_state_t new_state) {
  pipe_state_t old_state = atomic_exchange(&p->state, new_state);
  if (old_state != new_state) {
    PIPE_LOGI("State: %s -> %s", pipe_state_to_str(old_state),
              pipe_state_to_str(new_state));
    emit_app_event(p, PIPE_EVT_STATE_CHANGED, PIPE_OK, &p->cur_info);
  }
}

static void stage_evt_cb(pipe_t p, const pipe_stage_evt_t *evt) {
  if (!p || !evt || !p->msg_queue) {
    return;
  }

  pipe_msg_t msg = {0};
  msg.session_id = atomic_load(&p->session_id);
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
  if (!cfg || cfg->rate == 0U) {
    return false;
  }
  if (cfg->bits != 16U && cfg->bits != 24U && cfg->bits != 32U) {
    return false;
  }
  if (cfg->mode != 1U && cfg->mode != 2U) {
    return false;
  }
  uint8_t container_bytes = (cfg->bits == 16U) ? 2U : 4U;
  return (cfg->frame_size == (uint8_t)(container_bytes * cfg->mode));
}

/* ====================================================================
 * 4. Obsługa komend i zdarzeń wewnątrz ctrl_task
 * ==================================================================== */

static void cleanup_active_stream(pipe_t p) {
  atomic_fetch_add(&p->session_id, 1U);
  /* 1. Natychmiastowe przerwanie blokującego I/O przed parkowaniem etapów */
  if (p->src_opened) {
    if (p->cur_src.id == PIPE_SRC_TCP_STREAM && p->src_tcp) {
      asrc_tcp_abort(p->src_tcp);
    } else if (p->cur_src.id == PIPE_SRC_NET_RADIO && p->src_radio) {
      asrc_radio_abort(p->src_radio);
    }
  }

  bool all_parked = pipe_stages_stop_all(p, PIPE_STAGE_CTRL_TIMEOUT_MS);
  if (!all_parked) {
    PIPE_LOGW("Timeout while parking worker stages — waiting for driver exit");
    all_parked = pipe_stages_stop_all(p, 1200U);
  }

  /* 2. Zamknięcie aktywnego źródła */
  if (p->src_opened) {
    if (p->cur_src.ops && p->cur_src.ops->close) {
      p->cur_src.ops->close(p->cur_src.ctx);
    }
    p->src_opened = false;
  }

  /* 3. Wyłączenie I2S TX oraz wyczyszczenie buforów */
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

static pipe_err_t bind_source_from_cfg(pipe_t p, const pipe_src_cfg_t *cfg,
                                       pipe_active_src_t *out_src) {
  memset(out_src, 0, sizeof(*out_src));
  out_src->id = cfg->src_id;
  out_src->codec = cfg->codec;
  out_src->is_raw_pcm = cfg->is_raw_pcm;
  out_src->pcm_cfg = cfg->pcm_cfg;

  switch (cfg->src_id) {
  case PIPE_SRC_TCP_STREAM: {
    if (!p->src_tcp || cfg->args.tcp_stream.host[0] == '\0' ||
        cfg->args.tcp_stream.port == 0U) {
      return PIPE_ERR_INVALID_ARG;
    }

    asrc_tcp_err_t terr = asrc_tcp_set_target(
        p->src_tcp, cfg->args.tcp_stream.host, cfg->args.tcp_stream.port,
        cfg->args.tcp_stream.total_bytes, cfg->args.tcp_stream.start_offset);
    if (terr != ASRC_TCP_OK) {
      PIPE_LOGE("asrc_tcp_set_target failed (%d)", (int)terr);
      return PIPE_ERR_FAIL;
    }

    out_src->name = "tcp_stream";
    out_src->ops = &s_tcp_adapter_ops;
    out_src->ctx = p->src_tcp;
    return PIPE_OK;
  }

  case PIPE_SRC_I2S_DIN: {
    if (!p->i2s_rx || !cfg->is_raw_pcm) {
      return PIPE_ERR_INVALID_ARG;
    }
    if (ai2s_reconfig(p->i2s_rx, &cfg->pcm_cfg) != AI2S_OK) {
      PIPE_LOGE("ai2s_reconfig failed for i2s_rx");
      return PIPE_ERR_FAIL;
    }

    out_src->name = "i2s_din";
    out_src->ops = &s_i2s_rx_adapter_ops;
    out_src->ctx = p->i2s_rx;
    return PIPE_OK;
  }

  case PIPE_SRC_NET_RADIO: {
    if (!p->src_radio || cfg->args.net_radio.url[0] == '\0' ||
        cfg->is_raw_pcm) {
      return PIPE_ERR_INVALID_ARG;
    }

    asrc_radio_err_t rerr =
        asrc_radio_set_url(p->src_radio, cfg->args.net_radio.url);
    if (rerr != ASRC_RADIO_OK) {
      PIPE_LOGE("asrc_radio_set_url failed: %s", asrc_radio_err_to_str(rerr));
      return PIPE_ERR_INVALID_ARG;
    }

    out_src->name = "net_radio";
    out_src->ops = &s_radio_adapter_ops;
    out_src->ctx = p->src_radio;
    return PIPE_OK;
  }

  default:
    return PIPE_ERR_INVALID_ARG;
  }
}

static pipe_err_t handle_cmd_play(pipe_t p, const pipe_src_cfg_t *cfg) {
  pipe_state_t st = atomic_load(&p->state);
  if (st == PIPE_STATE_STOPPED) {
    return PIPE_ERR_STATE;
  }

  cleanup_active_stream(p);

  pipe_active_src_t next_src;
  pipe_err_t berr = bind_source_from_cfg(p, cfg, &next_src);
  if (berr != PIPE_OK) {
    set_pipe_state(p, PIPE_STATE_IDLE);
    return berr;
  }

  p->cur_src = next_src;

  if (p->cur_src.is_raw_pcm) {
    abuf_cfg_t pcm_bcfg = {
        .mem = ABUF_MEM_PSRAM,
        .capacity_bytes = p->pcm_buf_bytes,
        .frame_size = p->cur_src.pcm_cfg.frame_size,
    };
    if (abuf_reinit(p->buf_pcm, &pcm_bcfg) != ABUF_OK) {
      PIPE_LOGE("buf_pcm reinit failed for raw PCM (frame_size=%u)",
                p->cur_src.pcm_cfg.frame_size);
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }

    if (ai2s_reconfig(p->i2s_tx, &p->cur_src.pcm_cfg) != AI2S_OK) {
      PIPE_LOGE("ai2s_reconfig failed for raw PCM");
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }

    p->cur_info.sample_rate = p->cur_src.pcm_cfg.rate;
    p->cur_info.channels = p->cur_src.pcm_cfg.mode;
    p->cur_info.bits = p->cur_src.pcm_cfg.bits;

    atomic_fetch_add(&p->session_id, 1U);
    if (p->cur_src.ops->open && !p->cur_src.ops->open(p->cur_src.ctx)) {
      PIPE_LOGE("Failed to open source '%s'", p->cur_src.name);
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }
  } else if (p->cur_src.id == PIPE_SRC_NET_RADIO) {
    /* Dla NET_RADIO najpierw otwieramy strumień, aby odczytać Content-Type
     * i dobrać kodek przed adec_reinit(). */
    atomic_fetch_add(&p->session_id, 1U);
    if (p->cur_src.ops->open && !p->cur_src.ops->open(p->cur_src.ctx)) {
      PIPE_LOGE("Failed to open source '%s'", p->cur_src.name);
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }

    asrc_radio_info_t rinfo = {0};
    (void)asrc_radio_get_info(p->src_radio, &rinfo);

    adec_codec_t resolved = p->cur_src.codec;
    bool have_codec = !cfg->codec_auto;

    if (rinfo.codec == ASRC_RADIO_CODEC_MP3) {
      resolved = ADEC_CODEC_MP3;
      have_codec = true;
    } else if (rinfo.codec == ASRC_RADIO_CODEC_AAC) {
      resolved = ADEC_CODEC_AAC;
      have_codec = true;
    }

    if (!have_codec) {
      PIPE_LOGW("Unknown radio Content-Type, defaulting decoder to MP3");
      resolved = ADEC_CODEC_MP3;
    }

    adec_cfg_t dec_cfg = {.codec = resolved};
    if (adec_reinit(p->dec, &dec_cfg) != ADEC_OK) {
      PIPE_LOGE("adec_reinit failed for radio codec %d", (int)resolved);
      if (p->cur_src.ops->close) {
        p->cur_src.ops->close(p->cur_src.ctx);
      }
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }
    p->cur_src.codec = resolved;
  } else {
    adec_cfg_t dec_cfg = {
        .codec = p->cur_src.codec,
    };
    if (adec_reinit(p->dec, &dec_cfg) != ADEC_OK) {
      PIPE_LOGE("adec_reinit failed for codec %d", (int)p->cur_src.codec);
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }

    atomic_fetch_add(&p->session_id, 1U);
    if (p->cur_src.ops->open && !p->cur_src.ops->open(p->cur_src.ctx)) {
      PIPE_LOGE("Failed to open source '%s'", p->cur_src.name);
      memset(&p->cur_src, 0, sizeof(p->cur_src));
      set_pipe_state(p, PIPE_STATE_IDLE);
      return PIPE_ERR_FAIL;
    }
  }

  p->src_opened = true;
  p->tracks_played++;

  PIPE_LOGI("Playing source '%s' (%s)", p->cur_src.name,
            p->cur_src.is_raw_pcm ? "raw PCM" : "compressed");

  set_pipe_state(p, PIPE_STATE_BUFFERING);
  pipe_in_start(p);

  return PIPE_OK;
}

static pipe_err_t handle_cmd_pause(pipe_t p) {
  pipe_state_t st = atomic_load(&p->state);
  if (st != PIPE_STATE_RUNNING && st != PIPE_STATE_BUFFERING) {
    return PIPE_ERR_STATE;
  }

  if (!pipe_stages_stop_all(p, PIPE_STAGE_CTRL_TIMEOUT_MS)) {
    return PIPE_ERR_TIMEOUT;
  }

  ai2s_disable(p->i2s_tx);
  set_pipe_state(p, PIPE_STATE_PAUSED);
  return PIPE_OK;
}

static pipe_err_t handle_cmd_resume(pipe_t p) {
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
    set_pipe_state(p, PIPE_STATE_RUNNING);
  } else {
    if (!in_eos) {
      pipe_in_start(p);
    }
    set_pipe_state(p, PIPE_STATE_BUFFERING);
  }

  return PIPE_OK;
}

static pipe_err_t handle_cmd_stop(pipe_t p) {
  pipe_state_t st = atomic_load(&p->state);
  if (st == PIPE_STATE_STOPPED) {
    return PIPE_ERR_STATE;
  }
  if (st == PIPE_STATE_IDLE) {
    return PIPE_OK;
  }

  cleanup_active_stream(p);
  set_pipe_state(p, PIPE_STATE_IDLE);
  return PIPE_OK;
}

static void handle_evt_prebuf_done(pipe_t p) {
  if (atomic_load(&p->state) != PIPE_STATE_BUFFERING) {
    return;
  }

  if (p->cur_src.is_raw_pcm) {
    if (ai2s_enable(p->i2s_tx) != AI2S_OK) {
      PIPE_LOGE("Failed to enable I2S TX for raw PCM");
      cleanup_active_stream(p);
      set_pipe_state(p, PIPE_STATE_ERROR);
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

  set_pipe_state(p, PIPE_STATE_RUNNING);
}

static void handle_evt_playback_done(pipe_t p) {
  if (atomic_load(&p->state) != PIPE_STATE_RUNNING) {
    return;
  }

  cleanup_active_stream(p);
  p->eos_cnt++;
  set_pipe_state(p, PIPE_STATE_IDLE);
  emit_app_event(p, PIPE_EVT_EOS, PIPE_OK, NULL);
}

static void handle_evt_error(pipe_t p, pipe_err_t err, bool is_decode_err) {
  pipe_state_t st = atomic_load(&p->state);
  if (st != PIPE_STATE_BUFFERING && st != PIPE_STATE_RUNNING) {
    return;
  }

  cleanup_active_stream(p);
  if (is_decode_err) {
    p->dec_err_cnt++;
  } else {
    p->src_err_cnt++;
  }

  pipe_err_t reported_err = (err != PIPE_OK) ? err : PIPE_ERR_FAIL;
  set_pipe_state(p, PIPE_STATE_ERROR);
  emit_app_event(p, PIPE_EVT_ERROR, reported_err, NULL);
}

/* ====================================================================
 * 5. Główna pętla kontrolera (ctrl_task na CPU 0)
 * ==================================================================== */

static void pipe_ctrl_task(void *arg) {
  pipe_t p = (pipe_t)arg;
  pipe_msg_t msg;

  while (true) {
    if (xQueueReceive(p->msg_queue, &msg, portMAX_DELAY) != pdTRUE) {
      continue;
    }

    pipe_err_t res = PIPE_OK;
    bool is_sync_cmd = false;

    switch (msg.type) {
    case PIPE_MSG_ENGINE_START:
      is_sync_cmd = true;
      if (atomic_load(&p->state) != PIPE_STATE_STOPPED) {
        res = PIPE_ERR_STATE;
      } else {
        set_pipe_state(p, PIPE_STATE_IDLE);
      }
      break;

    case PIPE_MSG_ENGINE_STOP:
      is_sync_cmd = true;
      if (atomic_load(&p->state) != PIPE_STATE_STOPPED) {
        cleanup_active_stream(p);
        set_pipe_state(p, PIPE_STATE_STOPPED);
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
      res = handle_cmd_play(p, &msg.src_cfg);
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
      if (msg.session_id == atomic_load(&p->session_id)) {
        handle_evt_prebuf_done(p);
      }
      break;

    case PIPE_MSG_EVT_FORMAT_CHANGED:
      if (msg.session_id == atomic_load(&p->session_id)) {
        p->cur_info = msg.info;
        emit_app_event(p, PIPE_EVT_FORMAT_CHANGED, PIPE_OK, &p->cur_info);
      }
      break;

    case PIPE_MSG_EVT_META_CHANGED:
      if (msg.session_id == atomic_load(&p->session_id) && p->on_evt) {
        pipe_evt_t evt = {
            .id = PIPE_EVT_META_CHANGED,
            .state = atomic_load(&p->state),
            .err = PIPE_OK,
            .info = p->cur_info,
            .meta = msg.meta,
        };
        p->on_evt(p->user_ctx, &evt);
      }
      break;

    case PIPE_MSG_EVT_PLAYBACK_DONE:
      if (msg.session_id == atomic_load(&p->session_id)) {
        handle_evt_playback_done(p);
      }
      break;

    case PIPE_MSG_EVT_SRC_ERROR:
      if (msg.session_id == atomic_load(&p->session_id)) {
        handle_evt_error(p, msg.err, false);
      } else {
        PIPE_LOGD("Ignored stale SRC_ERROR (gen=%lu != %lu)",
                  (unsigned long)msg.session_id,
                  (unsigned long)atomic_load(&p->session_id));
      }
      break;

    case PIPE_MSG_EVT_DEC_ERROR:
      if (msg.session_id == atomic_load(&p->session_id)) {
        handle_evt_error(p, msg.err, true);
      }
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

static pipe_err_t send_sync_cmd(pipe_t p, pipe_msg_t *msg) {
  if (!is_valid_pipe(p)) {
    return PIPE_ERR_INVALID_ARG;
  }

  if (xSemaphoreTake(p->api_mutex, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }

  xSemaphoreTake(p->cmd_ack_sem, 0);

  p->sync_cmd_res = PIPE_ERR_FAIL;
  msg->out_err = &p->sync_cmd_res;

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

  pipe_err_t res = p->sync_cmd_res;
  xSemaphoreGive(p->api_mutex);
  return res;
}
/* ====================================================================
 * 6. Publiczne API z pipe.h
 * ==================================================================== */

pipe_err_t pipe_init(pipe_handle_storage_t *storage, const pipe_cfg_t *cfg,
                     pipe_t *out) {
  if (out) {
    *out = NULL;
  }
  if (!storage || !cfg || !out || !cfg->i2s_tx || !cfg->dec || !cfg->buf_cmp ||
      !cfg->buf_pcm) {
    return PIPE_ERR_INVALID_ARG;
  }

#if PIPE_PLATFORM_ESP
  if (!esp_ptr_internal(storage)) {
    PIPE_LOGE(
        "pipe_handle_storage_t must reside in internal SRAM (task stacks)");
    return PIPE_ERR_INVALID_ARG;
  }
#endif

  size_t cmp_bytes =
      cfg->cmp_buf_bytes ? cfg->cmp_buf_bytes : PIPE_DEFAULT_CMP_BUF_BYTES;
  size_t pcm_bytes =
      cfg->pcm_buf_bytes ? cfg->pcm_buf_bytes : PIPE_DEFAULT_PCM_BUF_BYTES;
  size_t prebuf_bytes =
      cfg->prebuffer_bytes ? cfg->prebuffer_bytes : PIPE_DEFAULT_PREBUF_BYTES;

  if (pcm_bytes < (PIPE_MAX_PCM_FRAME_BYTES * 2U)) {
    PIPE_LOGE("pcm_buf_bytes (%u) must be >= %u", (unsigned)pcm_bytes,
              (unsigned)(PIPE_MAX_PCM_FRAME_BYTES * 2U));
    return PIPE_ERR_INVALID_ARG;
  }
  if (prebuf_bytes > cmp_bytes) {
    prebuf_bytes = cmp_bytes / 2U;
  }

  struct pipe_s *p = (struct pipe_s *)storage;
  memset(p, 0, sizeof(*p));

  p->i2s_tx = cfg->i2s_tx;
  p->dec = cfg->dec;
  p->buf_cmp = cfg->buf_cmp;
  p->buf_pcm = cfg->buf_pcm;
  p->src_tcp = cfg->src_tcp;
  p->src_radio = cfg->src_radio;
  p->i2s_rx = cfg->i2s_rx;

  if (p->src_radio) {
    (void)asrc_radio_set_meta_cb(p->src_radio, radio_meta_cb, p);
  }

  p->cmp_buf_bytes = cmp_bytes;
  p->pcm_buf_bytes = pcm_bytes;
  p->prebuffer_bytes = prebuf_bytes;
  p->on_evt = cfg->on_evt;
  p->user_ctx = cfg->user_ctx;
  p->on_stage_evt = stage_evt_cb;

  atomic_init(&p->state, PIPE_STATE_STOPPED);
  atomic_init(&p->input_eos, false);
  atomic_init(&p->decode_eos, false);
  atomic_init(&p->prebuf_ready, false);
  atomic_init(&p->fmt_change_pending, false);
  atomic_init(&p->pcm_underruns, 0);
  atomic_init(&p->session_id, 0U);

  p->magic = PIPE_CTX_MAGIC;

  /* 1. Bufory pomocnicze w PSRAM (seam_buf oraz fmt_pcm_buf) */
  p->seam_buf = heap_caps_malloc(PIPE_SEAM_BUF_BYTES,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p->seam_buf) {
    p->seam_buf = heap_caps_malloc(PIPE_SEAM_BUF_BYTES, MALLOC_CAP_DEFAULT);
  }
  if (!p->seam_buf) {
    pipe_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  p->fmt_pcm_buf = heap_caps_malloc(PIPE_MAX_PCM_FRAME_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p->fmt_pcm_buf) {
    p->fmt_pcm_buf =
        heap_caps_malloc(PIPE_MAX_PCM_FRAME_BYTES, MALLOC_CAP_DEFAULT);
  }
  if (!p->fmt_pcm_buf) {
    pipe_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  /* 2. Prymitywy FreeRTOS */
  p->api_mutex = xSemaphoreCreateMutex();
  p->cmd_ack_sem = xSemaphoreCreateBinary();
  p->fmt_ack_sem = xSemaphoreCreateBinary();
  p->msg_queue = xQueueCreate(PIPE_CMD_QUEUE_LEN, sizeof(pipe_msg_t));
  p->stage_eg = xEventGroupCreate();

  if (!p->api_mutex || !p->cmd_ack_sem || !p->fmt_ack_sem || !p->msg_queue ||
      !p->stage_eg) {
    pipe_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  /* 3. Statyczne taski FreeRTOS (stosy ulokowane wewnątrz storage w SRAM) */
  p->in_task_h = xTaskCreateStaticPinnedToCore(
      pipe_in_task, "pipe_in", PIPE_IN_TASK_STACK / sizeof(StackType_t), p,
      PIPE_IN_TASK_PRIO, p->in_stack, &p->in_tcb, PIPE_IN_TASK_CORE);

  p->dec_task_h = xTaskCreateStaticPinnedToCore(
      pipe_dec_task, "pipe_dec", PIPE_DEC_TASK_STACK / sizeof(StackType_t), p,
      PIPE_DEC_TASK_PRIO, p->dec_stack, &p->dec_tcb, PIPE_DEC_TASK_CORE);

  p->out_task_h = xTaskCreateStaticPinnedToCore(
      pipe_out_task, "pipe_out", PIPE_OUT_TASK_STACK / sizeof(StackType_t), p,
      PIPE_OUT_TASK_PRIO, p->out_stack, &p->out_tcb, PIPE_OUT_TASK_CORE);

  p->ctrl_task_h = xTaskCreateStaticPinnedToCore(
      pipe_ctrl_task, "pipe_ctrl", PIPE_CTRL_TASK_STACK / sizeof(StackType_t),
      p, PIPE_CTRL_TASK_PRIO, p->ctrl_stack, &p->ctrl_tcb, PIPE_CTRL_TASK_CORE);

  if (!p->in_task_h || !p->dec_task_h || !p->out_task_h || !p->ctrl_task_h) {
    pipe_destroy(p);
    return PIPE_ERR_NO_MEM;
  }

  *out = p;
  return PIPE_OK;
}

pipe_err_t pipe_destroy(pipe_t p) {
  if (!is_valid_pipe(p)) {
    return PIPE_ERR_INVALID_ARG;
  }

  if (p->ctrl_task_h && p->msg_queue && p->cmd_ack_sem) {
    TaskHandle_t ctrl_h = p->ctrl_task_h;
    pipe_msg_t msg = {.type = PIPE_MSG_ENGINE_DESTROY};
    pipe_err_t destroy_res = PIPE_OK;
    msg.out_err = &destroy_res;

    if (xQueueSend(p->msg_queue, &msg,
                   pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) != pdTRUE) {
      PIPE_LOGE("Destroy command queue timeout — aborting to prevent UAF");
      return PIPE_ERR_TIMEOUT;
    }

    if (xSemaphoreTake(p->cmd_ack_sem,
                       pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS +
                                     PIPE_STAGE_CTRL_TIMEOUT_MS)) != pdTRUE ||
        destroy_res != PIPE_OK) {
      PIPE_LOGE("Worker tasks still running — aborting to prevent UAF");
      return PIPE_ERR_TIMEOUT;
    }

    /* Czekaj aż IDLE task posprząta TCB/stos ctrl_task przed wyzerowaniem */
    for (uint32_t i = 0; i < 50U; ++i) {
      if (eTaskGetState(ctrl_h) == eDeleted) {
        break;
      }
      vTaskDelay(1);
    }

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
  if (p->seam_buf) {
    heap_caps_free(p->seam_buf);
  }
  if (p->fmt_pcm_buf) {
    heap_caps_free(p->fmt_pcm_buf);
  }

  /* Uwaga: i2s_tx, dec, buf_cmp, buf_pcm, src_tcp nie są niszczone —
   * należą do warstwy wyższej, która przekazała je w pipe_cfg_t. */
  p->magic = 0;
  memset(p, 0, sizeof(*p));
  return PIPE_OK;
}

pipe_err_t pipe_start(pipe_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_ENGINE_START};
  return send_sync_cmd(p, &msg);
}

pipe_err_t pipe_stop(pipe_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_ENGINE_STOP};
  return send_sync_cmd(p, &msg);
}

pipe_err_t pipe_cmd_play(pipe_t p, const pipe_src_cfg_t *cfg) {
  if (!is_valid_pipe(p) || !cfg) {
    return PIPE_ERR_INVALID_ARG;
  }
  if (cfg->is_raw_pcm && !validate_raw_pcm_cfg(&cfg->pcm_cfg)) {
    return PIPE_ERR_INVALID_ARG;
  }

  pipe_msg_t msg = {
      .type = PIPE_MSG_CMD_PLAY,
      .src_cfg = *cfg,
  };
  return send_sync_cmd(p, &msg);
}

pipe_err_t pipe_cmd_pause(pipe_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_CMD_PAUSE};
  return send_sync_cmd(p, &msg);
}

pipe_err_t pipe_cmd_resume(pipe_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_CMD_RESUME};
  return send_sync_cmd(p, &msg);
}

pipe_err_t pipe_cmd_stop(pipe_t p) {
  pipe_msg_t msg = {.type = PIPE_MSG_CMD_STOP};
  return send_sync_cmd(p, &msg);
}

pipe_err_t pipe_get_diag(pipe_t p, pipe_diag_t *out) {
  if (!is_valid_pipe(p) || !out) {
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

pipe_err_t pipe_reset_diag(pipe_t p) {
  if (!is_valid_pipe(p)) {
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

const char *pipe_err_to_str(pipe_err_t err) {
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

const char *pipe_state_to_str(pipe_state_t state) {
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
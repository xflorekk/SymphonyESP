/**
 * @file app.c
 * @brief ESP32-S3 application mediator (WIFI <-> CTRL_SRV <-> CTRL_UART <->
 *        PIPE).
 *
 * @note Static allocation only (zero malloc). WROOM is a UART slave that emits
 *       events and accepts commands (Mode C: fire-and-forget).
 *       Currently PIPE supports only TCP stream (APP_SRC_SERVER); NET_RADIO
 *       and I2S_DIN (APP_SRC_BT pipe config) return APP_ERR_NOT_SUPPORTED.
 */

#include "app.h"
#include "app_priv.h"
#include "ctrl_srv.h"
#include "ctrl_uart.h"

#include <esp_memory_utils.h>
#include <stdatomic.h>
#include <string.h>

#define APP_CTX_MAGIC 0x41505031UL /* "APP1" */
#define APP_DESTROY_TIMEOUT_MS 2000U
#define APP_CMD_ENQUEUE_TIMEOUT_MS 100U
#define APP_QSET_LEN (APP_CMD_QUEUE_LEN + APP_EVT_QUEUE_LEN + 1U)

/* ====================================================================
 * 1. Opaque context struct (placed in app_storage_handle_t)
 * ==================================================================== */

struct app_s {
  uint32_t magic;

  app_status_t status;
  app_diag_t diag;
  uint32_t start_tick;
  uint32_t next_uart_req_id; /*!< Starts at 1; 0 reserved for push sync */

  /* Borrowed subsystem handles (set via app_cfg_t / app_set_*) */
  _Atomic wifi_t wifi;
  _Atomic ctrl_srv_t ctrl_srv;
  _Atomic ctrl_uart_t ctrl_uart;
  _Atomic pipe_t pipe;

  /* Reusable serializer scratch buffer (keeps app_task stack small) */
  char tx_buf[APP_TX_BUF_SIZE];

  /* FreeRTOS primitives (static allocation — zero malloc) */
  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[APP_CMD_QUEUE_LEN * sizeof(app_cmd_t)];
  QueueHandle_t cmd_q;

  StaticQueue_t evt_q_buf;
  uint8_t evt_q_storage[APP_EVT_QUEUE_LEN * sizeof(app_evt_t)];
  QueueHandle_t evt_q;

  StaticSemaphore_t destroy_sem_buf;
  SemaphoreHandle_t destroy_sem;

  StaticSemaphore_t destroy_ack_sem_buf;
  SemaphoreHandle_t destroy_ack_sem;

  QueueSetHandle_t qset;

  StaticTask_t task_tcb;
  StackType_t task_stack[APP_TASK_STACK / sizeof(StackType_t)];
  TaskHandle_t task_h;

  _Atomic bool running;
  _Atomic bool started;
};

_Static_assert(sizeof(struct app_s) <= sizeof(app_storage_handle_t),
               "increase APP_STORAGE_SIZE");

/* ====================================================================
 * 2. Internal helpers
 * ==================================================================== */

static inline bool is_valid_app(const struct app_s *app) {
  return (app != NULL && app->magic == APP_CTX_MAGIC);
}

static uint32_t now_ms(void) {
  return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static uint32_t uptime_sec(const struct app_s *app) {
  uint32_t elapsed_ms =
      (uint32_t)((xTaskGetTickCount() - app->start_tick) * portTICK_PERIOD_MS);
  return elapsed_ms / 1000U;
}

static void copy_str_bounded(char *dst, size_t dst_cap, const char *src) {
  if (!dst || dst_cap == 0) {
    return;
  }
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strnlen(src, dst_cap - 1U);
  if (len > 0) {
    memcpy(dst, src, len);
  }
  dst[len] = '\0';
}

static void merge_meta(app_audio_meta_t *dst, const app_audio_meta_t *src) {
  if ((src->mask & APP_META_TITLE_SET) != 0U) {
    copy_str_bounded(dst->title, sizeof(dst->title), src->title);
    dst->mask |= APP_META_TITLE_SET;
  }
  if ((src->mask & APP_META_ARTIST_SET) != 0U) {
    copy_str_bounded(dst->artist, sizeof(dst->artist), src->artist);
    dst->mask |= APP_META_ARTIST_SET;
  }
}

static app_play_state_t map_pipe_state(pipe_state_t st) {
  switch (st) {
  case PIPE_STATE_BUFFERING:
    return APP_PLAY_BUFFERING;
  case PIPE_STATE_RUNNING:
    return APP_PLAY_RUNNING;
  case PIPE_STATE_PAUSED:
    return APP_PLAY_PAUSED;
  case PIPE_STATE_ERROR:
    return APP_PLAY_ERROR;
  case PIPE_STATE_IDLE:
  case PIPE_STATE_STOPPED:
  default:
    return APP_PLAY_IDLE;
  }
}

static app_play_state_t map_bt_play_state(app_bt_play_state_t st) {
  switch (st) {
  case APP_BT_PLAY_BUFFERING:
    return APP_PLAY_BUFFERING;
  case APP_BT_PLAY_RUNNING:
    return APP_PLAY_RUNNING;
  case APP_BT_PLAY_PAUSED:
    return APP_PLAY_PAUSED;
  case APP_BT_PLAY_ERROR:
    return APP_PLAY_ERROR;
  case APP_BT_PLAY_IDLE:
  default:
    return APP_PLAY_IDLE;
  }
}

static bool map_codec_to_adec(app_codec_t codec, adec_codec_t *out) {
  switch (codec) {
  case APP_CODEC_MP3:
    *out = ADEC_CODEC_MP3;
    return true;
  case APP_CODEC_AAC:
    *out = ADEC_CODEC_AAC;
    return true;
  case APP_CODEC_PCM:
  case APP_CODEC_NONE:
  default:
    return false;
  }
}

/* ---- Queue enqueue helpers (internal only) ---- */

static void enqueue_cmd(app_t app, const app_cmd_t *cmd) {
  if (!is_valid_app(app) || !cmd || !atomic_load(&app->running)) {
    return;
  }
  if (xQueueSend(app->cmd_q, cmd,
                 pdMS_TO_TICKS(APP_CMD_ENQUEUE_TIMEOUT_MS)) != pdTRUE) {
    atomic_fetch_add_explicit(&app->diag.dropped_cmd, 1U, memory_order_relaxed);
    APP_LOGW("cmd_q full, dropped cmd=%d", (int)cmd->id);
  }
}

static void enqueue_evt(app_t app, const app_evt_t *evt) {
  if (!is_valid_app(app) || !evt || !atomic_load(&app->running)) {
    return;
  }
  if (xQueueSend(app->evt_q, evt, 0) != pdTRUE) {
    atomic_fetch_add_explicit(&app->diag.dropped_evt, 1U, memory_order_relaxed);
    APP_LOGW("evt_q full, dropped evt=%d", (int)evt->id);
  }
}

/* ---- Northbound TX helpers (PC TCP clients) ---- */

static void send_unicast_len(app_t app, const app_cmd_t *cmd, int len) {
  if (len <= 0) {
    APP_LOGW("net serialize err: %d", len);
    return;
  }
  if (cmd->origin != APP_CMD_ORIGIN_SRV || cmd->client_fd < 0) {
    return;
  }
  ctrl_srv_t srv = atomic_load(&app->ctrl_srv);
  if (!srv) {
    return;
  }
  ctrl_srv_err_t err =
      ctrl_srv_send_to(srv, cmd->client_fd, app->tx_buf, (size_t)len);
  if (err != CTRL_SRV_OK) {
    APP_LOGW("ctrl_srv_send_to(fd=%d) failed: %s", cmd->client_fd,
             ctrl_srv_err_to_str(err));
  }
}

static void reply_ok(app_t app, const app_cmd_t *cmd) {
  if (cmd->origin != APP_CMD_ORIGIN_SRV || cmd->client_fd < 0) {
    return;
  }
  int len =
      app_proto_net_ser_ok(app->tx_buf, sizeof(app->tx_buf), cmd->req_id);
  send_unicast_len(app, cmd, len);
}

static void reply_err(app_t app, const app_cmd_t *cmd, app_err_code_t code,
                      const char *detail) {
  app->diag.err_cnt++;
  if (cmd->origin != APP_CMD_ORIGIN_SRV || cmd->client_fd < 0) {
    return;
  }
  int len = app_proto_net_ser_err(app->tx_buf, sizeof(app->tx_buf), cmd->req_id,
                                  code, detail);
  send_unicast_len(app, cmd, len);
}

static void broadcast_evt(app_t app, const app_evt_t *evt) {
  if (!app->status.net_up) {
    return;
  }
  ctrl_srv_t srv = atomic_load(&app->ctrl_srv);
  if (!srv) {
    return;
  }
  int len =
      app_proto_net_ser_evt(app->tx_buf, sizeof(app->tx_buf), evt, now_ms());
  if (len <= 0) {
    APP_LOGW("net evt serialize err=%d (evt=%d)", len, (int)evt->id);
    return;
  }
  ctrl_srv_err_t err = ctrl_srv_send_all(srv, app->tx_buf, (size_t)len);
  if (err != CTRL_SRV_OK && err != CTRL_SRV_ERR_NO_CLIENT) {
    APP_LOGW("ctrl_srv_send_all failed: %s", ctrl_srv_err_to_str(err));
  }
}

static void emit_src_evt(app_t app, app_audio_src_t src) {
  app_evt_t evt = {
      .id = APP_EVT_AUDIO_SRC_CHANGED,
      .args.audio_src = src,
  };
  broadcast_evt(app, &evt);
}

static void emit_state_evt(app_t app, app_play_state_t st) {
  app_evt_t evt = {
      .id = APP_EVT_AUDIO_STATE_CHANGED,
      .args.audio_state = st,
  };
  broadcast_evt(app, &evt);
}

static void emit_fmt_evt(app_t app, const app_audio_fmt_t *fmt) {
  app_evt_t evt = {
      .id = APP_EVT_AUDIO_FORMAT_CHANGED,
      .args.audio_fmt = *fmt,
  };
  broadcast_evt(app, &evt);
}

static void emit_vol_evt(app_t app, uint8_t vol_per) {
  app_evt_t evt = {
      .id = APP_EVT_AUDIO_VOLUME_CHANGED,
      .args.audio.vol_per = vol_per,
  };
  broadcast_evt(app, &evt);
}

static void emit_meta_evt(app_t app, const app_audio_meta_t *meta) {
  app_evt_t evt = {
      .id = APP_EVT_AUDIO_META_CHANGED,
      .args.meta = *meta,
  };
  broadcast_evt(app, &evt);
}

static void set_active_play_state(app_t app, app_play_state_t new_st) {
  if (app->status.play_state != new_st) {
    app->status.play_state = new_st;
    emit_state_evt(app, new_st);
  }
}

/* ---- Southbound TX helper (S3 -> WROOM BT slave over UART) ---- */

static app_err_code_t send_bt_cmd(app_t app, app_bt_cmd_id_t id,
                                  uint8_t vol_per, bool push_sync) {
  ctrl_uart_t cu = atomic_load(&app->ctrl_uart);
  if (!cu) {
    app->diag.uart_tx_err++;
    return APP_ERR_UNAVAILABLE;
  }

  uint32_t req_id = 0U;
  if (!push_sync) {
    req_id = app->next_uart_req_id++;
    if (app->next_uart_req_id == 0U) {
      app->next_uart_req_id = 1U;
    }
  }

  app_bt_cmd_t bt_cmd = {
      .id = id,
      .vol_per = vol_per,
  };

  int len =
      app_proto_bt_ser_cmd(app->tx_buf, sizeof(app->tx_buf), req_id, &bt_cmd);
  if (len <= 0) {
    app->diag.uart_tx_err++;
    APP_LOGW("bt cmd serialize err=%d (cmd=%d)", len, (int)id);
    return (app_err_code_t)(-len);
  }

  ctrl_uart_err_t uerr =
      ctrl_uart_send(cu, (const uint8_t *)app->tx_buf, (size_t)len);
  if (uerr != CTRL_UART_OK) {
    app->diag.uart_tx_err++;
    APP_LOGW("ctrl_uart_send failed: %s", ctrl_uart_err_to_str(uerr));
    return APP_ERR_UART_TX;
  }

  return APP_ERR_OK;
}

/* ---- Source teardown helper (called on Phase 1 source transitions) ---- */

static bool is_pipe_src(app_audio_src_t src) {
  return (src == APP_SRC_SERVER || src == APP_SRC_NET_RADIO);
}

static void stop_current_source(app_t app) {
  switch (app->status.active_src) {
  case APP_SRC_SERVER: {
    pipe_t p = atomic_load(&app->pipe);
    if (p && app->status.play_state != APP_PLAY_IDLE) {
      pipe_err_t perr = pipe_cmd_stop(p);
      if (perr != PIPE_OK) {
        APP_LOGW("pipe_cmd_stop during src switch failed: %s",
                 pipe_err_to_str(perr));
      }
    }
    app->status.server.configured = false;
    break;
  }
  case APP_SRC_NET_RADIO: {
    pipe_t p = atomic_load(&app->pipe);
    if (p && app->status.play_state != APP_PLAY_IDLE) {
      pipe_err_t perr = pipe_cmd_stop(p);
      if (perr != PIPE_OK) {
        APP_LOGW("pipe_cmd_stop during src switch failed: %s",
                 pipe_err_to_str(perr));
      }
    }
    app->status.radio.configured = false;
    break;
  }
  case APP_SRC_BT: {
    app_err_code_t err = send_bt_cmd(app, APP_BT_CMD_STOP, 0U, false);
    if (err != APP_ERR_OK) {
      APP_LOGW("bt_stop during src switch failed: %s",
               app_proto_err_to_str(err));
    }
    break;
  }
  case APP_SRC_NONE:
  default:
    break;
  }

  memset(&app->status.active_fmt, 0, sizeof(app->status.active_fmt));
  memset(&app->status.active_meta, 0, sizeof(app->status.active_meta));
  set_active_play_state(app, APP_PLAY_IDLE);
}

/* ====================================================================
 * 3. Command handler (mediator logic)
 * ==================================================================== */

static void handle_cmd(app_t app, const app_cmd_t *cmd) {
  app->diag.cmd_cnt++;

  switch (cmd->id) {
  case APP_CMD_STATUS: {
    int len = app_proto_net_ser_status(app->tx_buf, sizeof(app->tx_buf),
                                       cmd->req_id, &app->status);
    if (len > 0) {
      send_unicast_len(app, cmd, len);
    } else {
      reply_err(app, cmd, (app_err_code_t)(-len), NULL);
    }
    break;
  }

  case APP_CMD_DIAG: {
    int len = app_proto_net_ser_diag(app->tx_buf, sizeof(app->tx_buf),
                                     cmd->req_id, &app->diag, uptime_sec(app));
    if (len > 0) {
      send_unicast_len(app, cmd, len);
    } else {
      reply_err(app, cmd, (app_err_code_t)(-len), NULL);
    }
    break;
  }

  /* ---- Phase 1: source selection ---- */
  case APP_CMD_SET_SRC_NONE:
    if (app->status.active_src == APP_SRC_NONE) {
      reply_ok(app, cmd);
      break;
    }
    stop_current_source(app);
    app->status.active_src = APP_SRC_NONE;
    reply_ok(app, cmd);
    emit_src_evt(app, APP_SRC_NONE);
    APP_LOGI("Source -> NONE");
    break;

  case APP_CMD_SET_SRC_SERVER:
    if (!atomic_load(&app->pipe)) {
      reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
      break;
    }
    if (app->status.active_src == APP_SRC_SERVER) {
      reply_ok(app, cmd);
      break;
    }
    stop_current_source(app);
    app->status.active_src = APP_SRC_SERVER;
    app->status.server.configured = false;
    reply_ok(app, cmd);
    emit_src_evt(app, APP_SRC_SERVER);
    APP_LOGI("Source -> SERVER");
    break;

  case APP_CMD_SET_SRC_NET_RADIO:
    if (!atomic_load(&app->pipe)) {
      reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
      break;
    }
    if (app->status.active_src == APP_SRC_NET_RADIO) {
      reply_ok(app, cmd);
      break;
    }
    stop_current_source(app);
    app->status.active_src = APP_SRC_NET_RADIO;
    app->status.radio.configured = false;
    reply_ok(app, cmd);
    emit_src_evt(app, APP_SRC_NET_RADIO);
    APP_LOGI("Source -> NET_RADIO");
    break;

  case APP_CMD_SET_SRC_BT: {
    if (!atomic_load(&app->ctrl_uart)) {
      reply_err(app, cmd, APP_ERR_UNAVAILABLE, "ctrl_uart not initialized");
      break;
    }
    if (app->status.active_src == APP_SRC_BT) {
      reply_ok(app, cmd);
      break;
    }
    app_err_code_t berr = send_bt_cmd(app, APP_BT_CMD_START, 0U, false);
    if (berr != APP_ERR_OK) {
      reply_err(app, cmd, berr, "bt_start tx failed");
      break;
    }
    stop_current_source(app);
    app->status.active_src = APP_SRC_BT;
    reply_ok(app, cmd);
    emit_src_evt(app, APP_SRC_BT);
    APP_LOGI("Source -> BT (slave enabled; I2S_DIN pending in pipe)");
    break;
  }

  /* ---- Phase 2: source configuration ---- */
  case APP_CMD_SET_SRC_SERVER_CFG: {
    if (app->status.active_src != APP_SRC_SERVER) {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "active_src != server");
      break;
    }
    pipe_t p = atomic_load(&app->pipe);
    if (!p) {
      reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
      break;
    }

    adec_codec_t dec_codec = ADEC_CODEC_MP3;
    if (!map_codec_to_adec(cmd->args.server_cfg.codec, &dec_codec)) {
      reply_err(app, cmd, APP_ERR_NOT_SUPPORTED, "unsupported server codec");
      break;
    }

    pipe_src_cfg_t src_cfg = {
        .src_id = PIPE_SRC_TCP_STREAM,
        .codec = dec_codec,
        .is_raw_pcm = false,
    };
    copy_str_bounded(src_cfg.args.tcp_stream.host,
                     sizeof(src_cfg.args.tcp_stream.host),
                     cmd->args.server_cfg.host);
    src_cfg.args.tcp_stream.port = cmd->args.server_cfg.port;
    src_cfg.args.tcp_stream.total_bytes = 0U;
    src_cfg.args.tcp_stream.start_offset = 0U;

    pipe_err_t perr = pipe_cmd_play(p, &src_cfg);
    if (perr != PIPE_OK) {
      app->diag.pipe_err_cnt++;
      APP_LOGE("pipe_cmd_play(TCP) failed: %s", pipe_err_to_str(perr));
      reply_err(app, cmd, APP_ERR_PIPE_FAIL, pipe_err_to_str(perr));
      break;
    }

    app->status.server.configured = true;
    copy_str_bounded(app->status.server.host, sizeof(app->status.server.host),
                     cmd->args.server_cfg.host);
    app->status.server.port = cmd->args.server_cfg.port;
    app->status.server.codec = cmd->args.server_cfg.codec;

    reply_ok(app, cmd);
    APP_LOGI("Server cfg -> %s:%u (codec=%s)", app->status.server.host,
             (unsigned)app->status.server.port,
             app_proto_codec_to_str(app->status.server.codec));
    break;
  }

  case APP_CMD_SET_SRC_NET_RADIO_CFG: {
    if (app->status.active_src != APP_SRC_NET_RADIO) {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "active_src != net_radio");
      break;
    }
    pipe_t p = atomic_load(&app->pipe);
    if (!p) {
      reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
      break;
    }

    adec_codec_t dec_codec = ADEC_CODEC_MP3;
    bool codec_auto = (cmd->args.net_radio_cfg.codec == APP_CODEC_NONE);
    if (!codec_auto &&
        !map_codec_to_adec(cmd->args.net_radio_cfg.codec, &dec_codec)) {
      reply_err(app, cmd, APP_ERR_NOT_SUPPORTED, "unsupported radio codec");
      break;
    }

    pipe_src_cfg_t src_cfg = {
        .src_id = PIPE_SRC_NET_RADIO,
        .codec = dec_codec,
        .codec_auto = codec_auto,
        .is_raw_pcm = false,
    };
    copy_str_bounded(src_cfg.args.net_radio.url,
                     sizeof(src_cfg.args.net_radio.url),
                     cmd->args.net_radio_cfg.url);

    pipe_err_t perr = pipe_cmd_play(p, &src_cfg);
    if (perr != PIPE_OK) {
      app->diag.pipe_err_cnt++;
      APP_LOGE("pipe_cmd_play(NET_RADIO) failed: %s", pipe_err_to_str(perr));
      reply_err(app, cmd, APP_ERR_PIPE_FAIL, pipe_err_to_str(perr));
      break;
    }

    app->status.radio.configured = true;
    copy_str_bounded(app->status.radio.url, sizeof(app->status.radio.url),
                     cmd->args.net_radio_cfg.url);
    app->status.radio.codec = cmd->args.net_radio_cfg.codec;

    reply_ok(app, cmd);
    APP_LOGI("Radio cfg -> %s (codec=%s)", app->status.radio.url,
             app_proto_codec_to_str(app->status.radio.codec));
    break;
  }

  case APP_CMD_SET_SRC_BT_CFG:
    if (app->status.active_src != APP_SRC_BT) {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "active_src != bt");
    } else {
      reply_err(app, cmd, APP_ERR_NOT_SUPPORTED,
                "i2s_din not implemented in pipe");
    }
    break;

  /* ---- Transport & audio control ---- */
  case APP_CMD_STOP:
    if (is_pipe_src(app->status.active_src)) {
      pipe_t p = atomic_load(&app->pipe);
      if (!p) {
        reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
        break;
      }
      pipe_err_t perr = pipe_cmd_stop(p);
      if (perr != PIPE_OK) {
        app->diag.pipe_err_cnt++;
        reply_err(app, cmd, APP_ERR_PIPE_FAIL, pipe_err_to_str(perr));
        break;
      }
      reply_ok(app, cmd);
      APP_LOGI("Pipe playback stopped");
    } else if (app->status.active_src == APP_SRC_BT) {
      app_err_code_t berr = send_bt_cmd(app, APP_BT_CMD_AUDIO_STOP, 0U, false);
      if (berr != APP_ERR_OK) {
        reply_err(app, cmd, berr, NULL);
        break;
      }
      reply_ok(app, cmd);
    } else {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "no active source");
    }
    break;

  case APP_CMD_PAUSE:
    if (is_pipe_src(app->status.active_src)) {
      pipe_t p = atomic_load(&app->pipe);
      if (!p) {
        reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
        break;
      }
      pipe_err_t perr = pipe_cmd_pause(p);
      if (perr != PIPE_OK) {
        app->diag.pipe_err_cnt++;
        reply_err(app, cmd, APP_ERR_PIPE_FAIL, pipe_err_to_str(perr));
        break;
      }
      reply_ok(app, cmd);
      APP_LOGI("Pipe playback paused");
    } else if (app->status.active_src == APP_SRC_BT) {
      app_err_code_t berr = send_bt_cmd(app, APP_BT_CMD_AUDIO_PAUSE, 0U, false);
      if (berr != APP_ERR_OK) {
        reply_err(app, cmd, berr, NULL);
        break;
      }
      reply_ok(app, cmd);
    } else {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "no active source");
    }
    break;

  case APP_CMD_RESUME:
    if (is_pipe_src(app->status.active_src)) {
      pipe_t p = atomic_load(&app->pipe);
      if (!p) {
        reply_err(app, cmd, APP_ERR_UNAVAILABLE, "pipe not initialized");
        break;
      }
      pipe_err_t perr = pipe_cmd_resume(p);
      if (perr != PIPE_OK) {
        app->diag.pipe_err_cnt++;
        reply_err(app, cmd, APP_ERR_PIPE_FAIL, pipe_err_to_str(perr));
        break;
      }
      reply_ok(app, cmd);
      APP_LOGI("Pipe playback resumed");
    } else if (app->status.active_src == APP_SRC_BT) {
      app_err_code_t berr = send_bt_cmd(app, APP_BT_CMD_AUDIO_PLAY, 0U, false);
      if (berr != APP_ERR_OK) {
        reply_err(app, cmd, berr, NULL);
        break;
      }
      reply_ok(app, cmd);
    } else {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "no active source");
    }
    break;

  case APP_CMD_SET_VOLUME:
    if (cmd->args.audio.vol > 100U) {
      reply_err(app, cmd, APP_ERR_RANGE, "vol must be 0..100");
      break;
    }
    app->status.master_vol = cmd->args.audio.vol;
    if (app->status.bt.conn_state == APP_BT_CONNECTED &&
        atomic_load(&app->ctrl_uart) != NULL) {
      app_err_code_t berr =
          send_bt_cmd(app, APP_BT_CMD_SET_VOLUME, app->status.master_vol, true);
      if (berr != APP_ERR_OK) {
        APP_LOGW("bt vol sync failed: %s", app_proto_err_to_str(berr));
      }
    }
    reply_ok(app, cmd);
    emit_vol_evt(app, app->status.master_vol);
    APP_LOGI("master_vol=%u", (unsigned)app->status.master_vol);
    break;

  case APP_CMD_SET_META:
    if (app->status.active_src != APP_SRC_SERVER) {
      reply_err(app, cmd, APP_ERR_INVALID_STATE, "set_meta requires server");
      break;
    }
    merge_meta(&app->status.active_meta, &cmd->args.meta);
    reply_ok(app, cmd);
    emit_meta_evt(app, &cmd->args.meta);
    break;

  case APP_CMD_NONE:
  default:
    reply_err(app, cmd, APP_ERR_UNKNOWN_CMD, NULL);
    break;
  }
}

/* ====================================================================
 * 4. Event handler
 * ==================================================================== */

static void handle_evt(app_t app, const app_evt_t *evt) {
  app->diag.evt_cnt++;

  switch (evt->id) {
  /* ---- Network (not broadcasted) ---- */
  case APP_EVT_NET_UP: {
    app->status.net_up = true;
    ctrl_srv_t srv = atomic_load(&app->ctrl_srv);
    APP_LOGI("Network UP, starting ctrl_srv...");
    if (srv) {
      ctrl_srv_err_t err = ctrl_srv_start(srv);
      if (err != CTRL_SRV_OK && err != CTRL_SRV_ERR_ALREADY_STARTED) {
        APP_LOGE("ctrl_srv_start failed: %s", ctrl_srv_err_to_str(err));
      }
    }
    break;
  }

  case APP_EVT_NET_DOWN: {
    app->status.net_up = false;
    ctrl_srv_t srv = atomic_load(&app->ctrl_srv);
    APP_LOGI("Network DOWN, stopping ctrl_srv and network stream...");
    if (srv) {
      (void)ctrl_srv_stop(srv);
    }
    if (is_pipe_src(app->status.active_src)) {
      pipe_t p = atomic_load(&app->pipe);
      if (p && app->status.play_state != APP_PLAY_IDLE) {
        (void)pipe_cmd_stop(p);
      }
      app->status.play_state = APP_PLAY_IDLE;
      app->status.server.configured = false;
      app->status.radio.configured = false;
    }
    break;
  }

  /* ---- Audio / PIPE ---- */
  case APP_EVT_AUDIO_STATE_CHANGED:
    if (is_pipe_src(app->status.active_src)) {
      app->status.play_state = evt->args.audio_state;
    }
    broadcast_evt(app, evt);
    break;

  case APP_EVT_AUDIO_FORMAT_CHANGED:
    if (is_pipe_src(app->status.active_src)) {
      app->status.active_fmt = evt->args.audio_fmt;
    }
    broadcast_evt(app, evt);
    break;

  case APP_EVT_AUDIO_EOS:
    APP_LOGI("Audio EOS");
    if (is_pipe_src(app->status.active_src)) {
      app->status.play_state = APP_PLAY_IDLE;
    }
    broadcast_evt(app, evt);
    break;

  case APP_EVT_AUDIO_ERROR:
    APP_LOGE("Audio error code=%d subcode=%ld", (int)evt->args.audio_err.code,
             (long)evt->args.audio_err.subcode);
    app->diag.err_cnt++;
    app->diag.pipe_err_cnt++;
    if (is_pipe_src(app->status.active_src)) {
      app->status.play_state = APP_PLAY_ERROR;
    }
    broadcast_evt(app, evt);
    break;

  case APP_EVT_AUDIO_META_CHANGED:
    if (is_pipe_src(app->status.active_src)) {
      merge_meta(&app->status.active_meta, &evt->args.meta);
    }
    broadcast_evt(app, evt);
    break;

  case APP_EVT_AUDIO_SRC_CHANGED:
  case APP_EVT_AUDIO_VOLUME_CHANGED:
    broadcast_evt(app, evt);
    break;

  /* ---- BT slave (WROOM events) ---- */
  case APP_EVT_BT_CONN_CHANGED: {
    app_bt_conn_state_t prev = app->status.bt.conn_state;
    app->status.bt.conn_state = evt->args.bt_state;
    APP_LOGI("BT conn: %s -> %s", app_proto_bt_conn_to_str(prev),
             app_proto_bt_conn_to_str(evt->args.bt_state));

    if (evt->args.bt_state == APP_BT_CONNECTED && prev != APP_BT_CONNECTED) {
      if (atomic_load(&app->ctrl_uart) != NULL) {
        app_err_code_t berr = send_bt_cmd(app, APP_BT_CMD_SYNC, 0U, false);
        if (berr != APP_ERR_OK) {
          APP_LOGW("bt_sync failed: %s", app_proto_err_to_str(berr));
        }
      }
    } else if (evt->args.bt_state == APP_BT_DISCONNECTED) {
      app->status.bt.audio_state = APP_BT_PLAY_IDLE;
      memset(&app->status.bt.fmt, 0, sizeof(app->status.bt.fmt));
      memset(&app->status.bt.meta, 0, sizeof(app->status.bt.meta));
      if (app->status.active_src == APP_SRC_BT) {
        memset(&app->status.active_fmt, 0, sizeof(app->status.active_fmt));
        memset(&app->status.active_meta, 0, sizeof(app->status.active_meta));
        set_active_play_state(app, APP_PLAY_IDLE);
      }
    }
    broadcast_evt(app, evt);
    break;
  }

  case APP_EVT_BT_AUDIO_STATE_CHANGED:
    app->status.bt.audio_state = evt->args.bt_audio_state;
    APP_LOGI("BT audio state: %s",
             app_proto_bt_play_state_to_str(evt->args.bt_audio_state));
    broadcast_evt(app, evt);
    if (app->status.active_src == APP_SRC_BT) {
      set_active_play_state(app, map_bt_play_state(evt->args.bt_audio_state));
    }
    break;

  case APP_EVT_BT_AUDIO_VOLUME_CHANGED:
    app->status.bt.vol_per = evt->args.bt_vol.vol_per;
    app->status.bt.vol_abs = evt->args.bt_vol.vol_abs;
    APP_LOGI("BT vol: %u%% (%u/127)", (unsigned)app->status.bt.vol_per,
             (unsigned)app->status.bt.vol_abs);
    broadcast_evt(app, evt);
    break;

  case APP_EVT_BT_AUDIO_FORMAT_CHANGED:
    app->status.bt.fmt = evt->args.audio_fmt;
    APP_LOGI("BT fmt: %lu Hz, %u ch, %u bit",
             (unsigned long)app->status.bt.fmt.sample_rate,
             (unsigned)app->status.bt.fmt.channels,
             (unsigned)app->status.bt.fmt.bits);
    broadcast_evt(app, evt);
    if (app->status.active_src == APP_SRC_BT) {
      app->status.active_fmt = evt->args.audio_fmt;
      emit_fmt_evt(app, &app->status.active_fmt);
    }
    break;

  case APP_EVT_BT_AUDIO_META_CHANGED:
    merge_meta(&app->status.bt.meta, &evt->args.meta);
    APP_LOGI("BT meta: title='%s' artist='%s'", app->status.bt.meta.title,
             app->status.bt.meta.artist);
    broadcast_evt(app, evt);
    if (app->status.active_src == APP_SRC_BT) {
      merge_meta(&app->status.active_meta, &evt->args.meta);
      emit_meta_evt(app, &evt->args.meta);
    }
    break;

  /* ---- Internal only (never broadcasted) ---- */
  case APP_EVT_CTRL_CLIENT_ADD:
    APP_LOGI("CTRL client connected: fd=%d", evt->args.client.fd);
    break;

  case APP_EVT_CTRL_CLIENT_DEL:
    APP_LOGI("CTRL client disconnected: fd=%d", evt->args.client.fd);
    break;

  case APP_EVT_NONE:
  default:
    break;
  }
}

/* ====================================================================
 * 5. Main task loop
 * ==================================================================== */

static void app_task(void *arg) {
  app_t app = (app_t)arg;

  while (true) {
    QueueSetMemberHandle_t active =
        xQueueSelectFromSet(app->qset, portMAX_DELAY);

    if (active == app->destroy_sem) {
      (void)xSemaphoreTake(app->destroy_sem, 0);
      break;
    }

    if (active == app->cmd_q) {
      app_cmd_t cmd;
      if (xQueueReceive(app->cmd_q, &cmd, 0) == pdTRUE) {
        handle_cmd(app, &cmd);
      }
    } else if (active == app->evt_q) {
      app_evt_t evt;
      if (xQueueReceive(app->evt_q, &evt, 0) == pdTRUE) {
        handle_evt(app, &evt);
      }
    }
  }

  APP_LOGI("APP task exiting");
  xSemaphoreGive(app->destroy_ack_sem);
  vTaskDelete(NULL);
}

/* ====================================================================
 * 6. Public lifecycle API
 * ==================================================================== */

app_err_t app_init(app_storage_handle_t *storage, const app_cfg_t *cfg,
                   app_t *out) {
  if (out) {
    *out = NULL;
  }
  if (!storage || !cfg || !out) {
    return APP_ERR_INVALID_ARG;
  }
  if (!esp_ptr_internal(storage)) {
    APP_LOGE("app_storage_handle_t must reside in internal SRAM");
    return APP_ERR_INVALID_ARG;
  }

  struct app_s *app = (struct app_s *)storage;
  memset(app, 0, sizeof(*app));

  app->magic = APP_CTX_MAGIC;
  app->start_tick = xTaskGetTickCount();
  app->next_uart_req_id = 1U;

  atomic_init(&app->wifi, cfg->wifi);
  atomic_init(&app->ctrl_srv, cfg->ctrl_srv);
  atomic_init(&app->ctrl_uart, cfg->ctrl_uart);
  atomic_init(&app->pipe, cfg->pipe);
  atomic_init(&app->running, true);
  atomic_init(&app->started, false);

  app->cmd_q = xQueueCreateStatic(APP_CMD_QUEUE_LEN, sizeof(app_cmd_t),
                                  app->cmd_q_storage, &app->cmd_q_buf);
  app->evt_q = xQueueCreateStatic(APP_EVT_QUEUE_LEN, sizeof(app_evt_t),
                                  app->evt_q_storage, &app->evt_q_buf);
  app->destroy_sem = xSemaphoreCreateBinaryStatic(&app->destroy_sem_buf);
  app->destroy_ack_sem =
      xSemaphoreCreateBinaryStatic(&app->destroy_ack_sem_buf);
  app->qset = xQueueCreateSet(APP_QSET_LEN);

  if (!app->cmd_q || !app->evt_q || !app->destroy_sem ||
      !app->destroy_ack_sem || !app->qset) {
    if (app->qset) {
      vQueueDelete(app->qset);
    }
    if (app->cmd_q) {
      vQueueDelete(app->cmd_q);
    }
    if (app->evt_q) {
      vQueueDelete(app->evt_q);
    }
    if (app->destroy_sem) {
      vSemaphoreDelete(app->destroy_sem);
    }
    if (app->destroy_ack_sem) {
      vSemaphoreDelete(app->destroy_ack_sem);
    }
    app->magic = 0U;
    memset(app, 0, sizeof(*app));
    return APP_ERR_NO_MEM;
  }

  xQueueAddToSet(app->cmd_q, app->qset);
  xQueueAddToSet(app->evt_q, app->qset);
  xQueueAddToSet(app->destroy_sem, app->qset);

  app->task_h = xTaskCreateStaticPinnedToCore(
      app_task, "app_task", APP_TASK_STACK / sizeof(StackType_t), app,
      APP_TASK_PRIO, app->task_stack, &app->task_tcb, APP_TASK_CORE);
  if (!app->task_h) {
    xQueueRemoveFromSet(app->cmd_q, app->qset);
    xQueueRemoveFromSet(app->evt_q, app->qset);
    xQueueRemoveFromSet(app->destroy_sem, app->qset);
    vQueueDelete(app->qset);
    vQueueDelete(app->cmd_q);
    vQueueDelete(app->evt_q);
    vSemaphoreDelete(app->destroy_sem);
    vSemaphoreDelete(app->destroy_ack_sem);
    app->magic = 0U;
    memset(app, 0, sizeof(*app));
    return APP_ERR_NO_MEM;
  }

  APP_LOGI("APP initialized. Storage used: %u / %u B",
           (unsigned)sizeof(struct app_s), (unsigned)APP_STORAGE_SIZE);

  *out = app;
  return APP_OK;
}

app_err_t app_destroy(app_t app) {
  if (!is_valid_app(app)) {
    return APP_ERR_INVALID_ARG;
  }

  atomic_store(&app->running, false);

  pipe_t p = atomic_load(&app->pipe);
  if (p) {
    (void)pipe_stop(p);
  }

  ctrl_srv_t srv = atomic_load(&app->ctrl_srv);
  if (srv) {
    (void)ctrl_srv_stop(srv);
  }

  TaskHandle_t task_h = app->task_h;
  xSemaphoreGive(app->destroy_sem);

  if (xSemaphoreTake(app->destroy_ack_sem,
                     pdMS_TO_TICKS(APP_DESTROY_TIMEOUT_MS)) != pdTRUE) {
    APP_LOGE("APP task did not exit in time — aborting destroy to prevent UAF");
    return APP_ERR_TIMEOUT;
  }

  for (uint32_t i = 0U; i < 50U; i++) {
    if (eTaskGetState(task_h) == eDeleted) {
      break;
    }
    vTaskDelay(1);
  }

  xQueueRemoveFromSet(app->cmd_q, app->qset);
  xQueueRemoveFromSet(app->evt_q, app->qset);
  xQueueRemoveFromSet(app->destroy_sem, app->qset);

  vQueueDelete(app->qset);
  vQueueDelete(app->cmd_q);
  vQueueDelete(app->evt_q);
  vSemaphoreDelete(app->destroy_sem);
  vSemaphoreDelete(app->destroy_ack_sem);

  app->magic = 0U;
  memset(app, 0, sizeof(*app));
  return APP_OK;
}

app_err_t app_start_system(app_t app) {
  if (!is_valid_app(app)) {
    return APP_ERR_INVALID_ARG;
  }
  if (atomic_load(&app->started)) {
    return APP_ERR_STATE;
  }

  APP_LOGI("Starting APP subsystems...");

  pipe_t p = atomic_load(&app->pipe);
  if (p) {
    pipe_err_t perr = pipe_start(p);
    if (perr != PIPE_OK) {
      APP_LOGE("pipe_start failed: %s", pipe_err_to_str(perr));
      return APP_ERR_FAIL;
    }
  }

  wifi_t w = atomic_load(&app->wifi);
  if (w) {
    wifi_err_t werr = wifi_start(w);
    if (werr != WIFI_OK) {
      APP_LOGE("wifi_start failed: %d", (int)werr);
      return APP_ERR_FAIL;
    }
  }

  atomic_store(&app->started, true);
  return APP_OK;
}

/* ====================================================================
 * 7. Subsystem handle binding & callbacks
 * ==================================================================== */

app_err_t app_set_handles(app_t app, wifi_t wifi, struct ctrl_srv_s *ctrl_srv,
                          pipe_t pipe) {
  if (!is_valid_app(app)) {
    return APP_ERR_INVALID_ARG;
  }
  atomic_store(&app->wifi, wifi);
  atomic_store(&app->ctrl_srv, ctrl_srv);
  atomic_store(&app->pipe, pipe);
  return APP_OK;
}

app_err_t app_set_ctrl_uart(app_t app, struct ctrl_uart_s *ctrl_uart) {
  if (!is_valid_app(app)) {
    return APP_ERR_INVALID_ARG;
  }
  atomic_store(&app->ctrl_uart, ctrl_uart);
  return APP_OK;
}

void app_wifi_on_evt_cb(void *ctx, wifi_evt_t evt,
                        const wifi_evt_data_t *data) {
  (void)data;
  app_t app = (app_t)ctx;
  if (!is_valid_app(app)) {
    return;
  }

  app_evt_t app_evt = {0};
  switch (evt) {
  case WIFI_EVT_GOT_IP:
    app_evt.id = APP_EVT_NET_UP;
    break;
  case WIFI_EVT_LOST_IP:
  case WIFI_EVT_DISCONNECTED:
  case WIFI_EVT_FAIL:
    app_evt.id = APP_EVT_NET_DOWN;
    break;
  case WIFI_EVT_CONNECTING:
  case WIFI_EVT_CONNECTED:
  default:
    return;
  }
  enqueue_evt(app, &app_evt);
}

void app_ctrl_srv_on_cmd_cb(void *ctx, const app_cmd_t *cmd) {
  enqueue_cmd((app_t)ctx, cmd);
}

void app_ctrl_srv_on_evt_cb(void *ctx, const app_evt_t *evt) {
  enqueue_evt((app_t)ctx, evt);
}

void app_ctrl_uart_on_evt_cb(void *ctx, const app_evt_t *evt) {
  enqueue_evt((app_t)ctx, evt);
}

void app_pipe_on_evt_cb(void *ctx, const pipe_evt_t *evt) {
  app_t app = (app_t)ctx;
  if (!is_valid_app(app) || !evt) {
    return;
  }

  app_evt_t app_evt = {0};
  switch (evt->id) {
  case PIPE_EVT_STATE_CHANGED:
    app_evt.id = APP_EVT_AUDIO_STATE_CHANGED;
    app_evt.args.audio_state = map_pipe_state(evt->state);
    break;
  case PIPE_EVT_FORMAT_CHANGED:
    app_evt.id = APP_EVT_AUDIO_FORMAT_CHANGED;
    app_evt.args.audio_fmt.sample_rate = evt->info.sample_rate;
    app_evt.args.audio_fmt.channels = evt->info.channels;
    app_evt.args.audio_fmt.bits = evt->info.bits;
    break;
  case PIPE_EVT_META_CHANGED:
    app_evt.id = APP_EVT_AUDIO_META_CHANGED;
    app_evt.args.meta.mask = evt->meta.mask;
    copy_str_bounded(app_evt.args.meta.title, sizeof(app_evt.args.meta.title),
                     evt->meta.title);
    copy_str_bounded(app_evt.args.meta.artist, sizeof(app_evt.args.meta.artist),
                     evt->meta.artist);
    break;
  case PIPE_EVT_EOS:
    app_evt.id = APP_EVT_AUDIO_EOS;
    break;
  case PIPE_EVT_ERROR:
    app_evt.id = APP_EVT_AUDIO_ERROR;
    app_evt.args.audio_err.code = APP_ERR_PIPE_FAIL;
    app_evt.args.audio_err.subcode = (int32_t)evt->err;
    break;
  default:
    return;
  }
  enqueue_evt(app, &app_evt);
}

const char *app_err_to_str(app_err_t err) {
  switch (err) {
  case APP_OK:
    return "OK";
  case APP_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case APP_ERR_NO_MEM:
    return "NO_MEM";
  case APP_ERR_STATE:
    return "STATE";
  case APP_ERR_TIMEOUT:
    return "TIMEOUT";
  case APP_ERR_FAIL:
    return "FAIL";
  default:
    return "UNKNOWN";
  }
}

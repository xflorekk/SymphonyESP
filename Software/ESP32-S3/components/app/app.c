/**
 * @file app.c
 * @note APP - mediator
 * - WIFI (wifi API)
 * - CTRL (srv / uart)
 * - PIPE (pipe API)
 */

#include "app.h"
#include "app_config.h"
#include "app_proto.h"
#include "app_sys.h"
#include "ctrl_srv.h"
#include "ctrl_uart.h"
#include "pipe.h"
#include "wifi.h"

#include <freertos/idf_additions.h>
#include <portmacro.h>
#include <stdatomic.h>
#include <string.h>

struct app_s {
  app_cfg_t cfg;

  _Atomic app_state_id_t state;
  _Atomic bool destroy_req;
  _Atomic ctrl_uart_t ctrl_uart;

  /* Queues and static buffers */
  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[APP_CMD_QUEUE_LEN * sizeof(app_cmd_t)];
  QueueHandle_t cmd_q;

  StaticQueue_t evt_q_buf;
  uint8_t evt_q_storage[APP_EVT_QUEUE_LEN * sizeof(app_evt_t)];
  QueueHandle_t evt_q;

  QueueSetHandle_t qset;

  /* Task and its static stack */
  StaticTask_t task_tcb;
  StackType_t task_stack[APP_TASK_STACK / sizeof(StackType_t)];
  TaskHandle_t task_h;

  uint32_t task_prio;
  uint32_t task_core;

  /* Diagnostics & status */
  app_diag_t diag;
  app_status_t status;
};

_Static_assert(sizeof(struct app_s) <= APP_STORAGE_SIZE,
               "increase APP_STORAGE_SIZE");

/* ====================================================================
 * 1. Helper functions
 * ==================================================================== */

static void set_state(app_t app, app_state_id_t new_state) {
  app_state_id_t old = atomic_exchange(&app->state, new_state);
  if (old != new_state) {
    APP_LOGI("State: %d -> %d", old, new_state);
  }
}

static void unicast_reply(app_t app, const app_cmd_t *cmd, const char *json,
                          int len) {
  if (len <= 0 || !json) {
    return;
  }
  if (cmd->origin == APP_CMD_ORIGIN_SRV && app->cfg.ctrl_srv &&
      cmd->client_fd >= 0) {
    ctrl_srv_send_to(app->cfg.ctrl_srv, cmd->client_fd, json, (size_t)len);
  } else if (cmd->origin == APP_CMD_ORIGIN_UART) {
    ctrl_uart_t cu = atomic_load(&app->ctrl_uart);
    if (cu) {
      ctrl_uart_send(cu, (const uint8_t *)json, (size_t)len);
    }
  }
}

static void broadcast_reply(app_t app, const char *json, int len) {
  if (len <= 0 || !json) {
    return;
  }
  if (app->cfg.ctrl_srv) {
    ctrl_srv_send_all(app->cfg.ctrl_srv, json, (size_t)len);
  }
}

static void clear_active_sources(app_t app) {
  app->status.tcp_stream.active = false;
  app->status.net_radio.active = false;
  app->status.i2s_din.active = false;
}

static bool send_pipe_cmd_reply(app_t app, const app_cmd_t *cmd,
                                pipe_err_t perr, char *buf, size_t buf_sz) {
  int len;
  if (perr == PIPE_OK) {
    len = app_proto_serialize_ok(cmd, buf, buf_sz);
    unicast_reply(app, cmd, buf, len);
    return true;
  }

  app->diag.err_cnt++;
  len = app_proto_serialize_err(cmd, APP_PROTO_ERR_UNKNOWN_CMD, buf, buf_sz);
  unicast_reply(app, cmd, buf, len);
  return false;
}

static void send_bt_uart_cmd(app_t app, const app_cmd_t *cmd, char *buf,
                             size_t buf_sz) {
  ctrl_uart_t cu = atomic_load(&app->ctrl_uart);
  if (!cu) {
    app->diag.err_cnt++;
    int len =
        app_proto_serialize_err(cmd, APP_PROTO_ERR_UNKNOWN_CMD, buf, buf_sz);
    unicast_reply(app, cmd, buf, len);
    return;
  }

  int len = app_proto_serialize_cmd(cmd, buf, buf_sz);
  if (len <= 0) {
    app->diag.err_cnt++;
    int elen = app_proto_serialize_err(cmd, (app_proto_err_t)len, buf, buf_sz);
    unicast_reply(app, cmd, buf, elen);
    return;
  }

  ctrl_uart_err_t uerr = ctrl_uart_send(cu, (const uint8_t *)buf, (size_t)len);
  if (uerr != CTRL_UART_OK) {
    app->diag.err_cnt++;
    APP_LOGW("ctrl_uart_send failed: %s", ctrl_uart_err_to_str(uerr));
    int elen =
        app_proto_serialize_err(cmd, APP_PROTO_ERR_BUF_TOO_SMALL, buf, buf_sz);
    unicast_reply(app, cmd, buf, elen);
    return;
  }

  /* Potwierdza przekazanie komendy do WROOM-a; ACK z WROOM-a przyjdzie jako
   * bt_ack/bt_err. */
  int olen = app_proto_serialize_ok(cmd, buf, buf_sz);
  unicast_reply(app, cmd, buf, olen);
}

/* ====================================================================
 * 2. Handlers for commands and events
 * ==================================================================== */

static void handle_cmd(app_t app, const app_cmd_t *cmd, char *buf,
                       size_t buf_sz) {
  int len;

  app->diag.cmd_cnt++;

  switch (cmd->cmd_id) {
  case APP_CMD_GET_STATUS:
    len = app_proto_serialize_status(&app->status, buf, buf_sz);
    unicast_reply(app, cmd, buf, len);
    break;

  case APP_CMD_SET_VOLUME: {
    app->status.audio.volume = cmd->args.audio.volume;
    len = app_proto_serialize_ok(cmd, buf, buf_sz);
    unicast_reply(app, cmd, buf, len);

    app_evt_t evt = {
        .evt_id = APP_EVT_AUDIO_VOLUME_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
        .args.audio.new_volume = cmd->args.audio.volume,
    };
    app_post_event(app, &evt);
    APP_LOGI("volume=%d", app->status.audio.volume);
    break;
  }

  case APP_CMD_PLAY_TCP_STREAM: {
    if (!app->cfg.pipe) {
      send_pipe_cmd_reply(app, cmd, PIPE_ERR_STATE, buf, buf_sz);
      break;
    }

    pipe_src_cfg_t src_cfg = {
        .src_id = PIPE_SRC_TCP_STREAM,
        .codec = (adec_codec_t)cmd->args.tcp_stream.codec,
        .is_raw_pcm = false,
    };
    strlcpy(src_cfg.args.tcp_stream.host, cmd->args.tcp_stream.host,
            sizeof(src_cfg.args.tcp_stream.host));
    src_cfg.args.tcp_stream.port = cmd->args.tcp_stream.port;

    pipe_err_t perr = pipe_cmd_play(app->cfg.pipe, &src_cfg);
    if (!send_pipe_cmd_reply(app, cmd, perr, buf, buf_sz)) {
      APP_LOGE("pipe_cmd_play(TCP) failed: %s", pipe_err_to_str(perr));
      break;
    }

    clear_active_sources(app);
    app->status.tcp_stream.codec = cmd->args.tcp_stream.codec;
    app->status.tcp_stream.port = cmd->args.tcp_stream.port;
    strlcpy(app->status.tcp_stream.host, cmd->args.tcp_stream.host,
            sizeof(app->status.tcp_stream.host));
    app->status.tcp_stream.active = true;

    app_evt_t evt = {
        .evt_id = APP_EVT_AUDIO_SOURCE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &evt);
    APP_LOGI("Playing TCP stream %s:%u (codec=%d)", app->status.tcp_stream.host,
             app->status.tcp_stream.port, (int)app->status.tcp_stream.codec);
    break;
  }

  case APP_CMD_PLAY_NET_RADIO: {
    if (!app->cfg.pipe) {
      send_pipe_cmd_reply(app, cmd, PIPE_ERR_STATE, buf, buf_sz);
      break;
    }

    pipe_src_cfg_t src_cfg = {
        .src_id = PIPE_SRC_NET_RADIO,
        .codec = (adec_codec_t)cmd->args.net_radio.codec,
        .is_raw_pcm = false,
    };
    strlcpy(src_cfg.args.net_radio.url, cmd->args.net_radio.url,
            sizeof(src_cfg.args.net_radio.url));

    pipe_err_t perr = pipe_cmd_play(app->cfg.pipe, &src_cfg);
    if (!send_pipe_cmd_reply(app, cmd, perr, buf, buf_sz)) {
      APP_LOGE("pipe_cmd_play(RADIO) failed: %s", pipe_err_to_str(perr));
      break;
    }

    clear_active_sources(app);
    app->status.net_radio.codec = cmd->args.net_radio.codec;
    strlcpy(app->status.net_radio.url, cmd->args.net_radio.url,
            sizeof(app->status.net_radio.url));
    app->status.net_radio.active = true;

    app_evt_t evt = {
        .evt_id = APP_EVT_AUDIO_SOURCE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &evt);
    APP_LOGI("Playing net radio: %s", app->status.net_radio.url);
    break;
  }

  case APP_CMD_PLAY_I2S_DIN: {
    if (!app->cfg.pipe) {
      send_pipe_cmd_reply(app, cmd, PIPE_ERR_STATE, buf, buf_sz);
      break;
    }

    uint32_t rate =
        cmd->args.i2s_din.sample_rate
            ? cmd->args.i2s_din.sample_rate
            : (app->status.bt.sample_rate ? app->status.bt.sample_rate
                                          : 44100U);
    uint8_t ch = cmd->args.i2s_din.channels
                     ? cmd->args.i2s_din.channels
                     : (app->status.bt.channels ? app->status.bt.channels : 2U);
    uint8_t bits = cmd->args.i2s_din.bits
                       ? cmd->args.i2s_din.bits
                       : (app->status.bt.bits ? app->status.bt.bits : 16U);

    pipe_src_cfg_t src_cfg = {
        .src_id = PIPE_SRC_I2S_DIN,
        .codec = (adec_codec_t)APP_CODEC_PCM,
        .is_raw_pcm = true,
        /* Dopasuj pola src_cfg.args.i2s_din do swojego pipe.h, jeśli istnieją
         */
    };

    pipe_err_t perr = pipe_cmd_play(app->cfg.pipe, &src_cfg);
    if (!send_pipe_cmd_reply(app, cmd, perr, buf, buf_sz)) {
      APP_LOGE("pipe_cmd_play(I2S_DIN) failed: %s", pipe_err_to_str(perr));
      break;
    }

    clear_active_sources(app);
    app->status.i2s_din.active = true;
    app->status.format.sample_rate = rate;
    app->status.format.channels = ch;
    app->status.format.bits = bits;

    app_evt_t evt = {
        .evt_id = APP_EVT_AUDIO_SOURCE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &evt);
    APP_LOGI("Playing I2S_DIN (%lu Hz, %u ch, %u bit)", (unsigned long)rate,
             (unsigned int)ch, (unsigned int)bits);
    break;
  }

  case APP_CMD_STOP: {
    pipe_err_t perr =
        app->cfg.pipe ? pipe_cmd_stop(app->cfg.pipe) : PIPE_ERR_STATE;
    if (send_pipe_cmd_reply(app, cmd, perr, buf, buf_sz)) {
      clear_active_sources(app);
      APP_LOGI("Playback stopped");
    }
    break;
  }

  case APP_CMD_PAUSE: {
    pipe_err_t perr =
        app->cfg.pipe ? pipe_cmd_pause(app->cfg.pipe) : PIPE_ERR_STATE;
    if (send_pipe_cmd_reply(app, cmd, perr, buf, buf_sz)) {
      APP_LOGI("Playback paused");
    }
    break;
  }

  case APP_CMD_RESUME: {
    pipe_err_t perr =
        app->cfg.pipe ? pipe_cmd_resume(app->cfg.pipe) : PIPE_ERR_STATE;
    if (send_pipe_cmd_reply(app, cmd, perr, buf, buf_sz)) {
      APP_LOGI("Playback resumed");
    }
    break;
  }

  case APP_CMD_BT_START:
  case APP_CMD_BT_STOP:
  case APP_CMD_BT_PLAY:
  case APP_CMD_BT_PAUSE:
  case APP_CMD_BT_STOP_AUDIO:
  case APP_CMD_BT_SET_VOLUME:
  case APP_CMD_BT_GET_VOLUME:
  case APP_CMD_BT_GET_METADATA:
  case APP_CMD_BT_GET_AUDIO_FORMAT:
    send_bt_uart_cmd(app, cmd, buf, buf_sz);
    break;

  default:
    len = app_proto_serialize_err(cmd, APP_PROTO_ERR_UNKNOWN_CMD, buf, buf_sz);
    unicast_reply(app, cmd, buf, len);
    break;
  }
}

static void handle_evt(app_t app, const app_evt_t *evt, char *buf,
                       size_t buf_sz) {
  int len = app_proto_serialize_evt(evt, buf, buf_sz);

  app->diag.evt_cnt++;

  switch (evt->evt_id) {
  case APP_EVT_WIFI_GOT_IP:
    APP_LOGI("Got IP, starting server...");
    if (app->cfg.ctrl_srv) {
      ctrl_srv_start(app->cfg.ctrl_srv);
    }
    break;

  case APP_EVT_WIFI_DISCONNECTED:
    APP_LOGI("WiFi Disconnected, stopping server and active stream...");
    if (app->cfg.ctrl_srv) {
      ctrl_srv_stop(app->cfg.ctrl_srv);
    }
    if (app->cfg.pipe &&
        (app->status.tcp_stream.active || app->status.net_radio.active)) {
      pipe_cmd_stop(app->cfg.pipe);
      clear_active_sources(app);
    }
    break;

  case APP_EVT_CTRL_SRV_NEW_CLIENT:
  case APP_EVT_CTRL_SRV_DELETE_CLIENT:
  case APP_EVT_AUDIO_VOLUME_CHANGED:
  case APP_EVT_AUDIO_FORMAT_CHANGED:
  case APP_EVT_AUDIO_STATE_CHANGED:
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;

  case APP_EVT_AUDIO_SOURCE_CHANGED:
    APP_LOGI("Audio source changed");
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;

  case APP_EVT_AUDIO_EOS:
    APP_LOGI("Playback reached EOS");
    clear_active_sources(app);
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;

  case APP_EVT_AUDIO_ERROR:
    APP_LOGE("Pipeline playback error");
    app->diag.err_cnt++;
    clear_active_sources(app);
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;

  /* --- Eventy z modułu BT slave (WROOM) --- */
  case APP_EVT_BT_CONNECTING:
    app->status.bt.state = APP_BT_STATE_CONNECTING;
    APP_LOGI("BT slave: connecting");
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_CONNECTED:
    app->status.bt.state = APP_BT_STATE_CONNECTED;
    APP_LOGI("BT slave: connected");
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_DISCONNECTING:
    app->status.bt.state = APP_BT_STATE_DISCONNECTING;
    APP_LOGI("BT slave: disconnecting");
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_DISCONNECTED:
    app->status.bt.state = APP_BT_STATE_DISCONNECTED;
    app->status.bt.audio_state = 0;
    app->status.bt.sample_rate = 0;
    app->status.bt.channels = 0;
    app->status.bt.bits = 0;
    app->status.bt.meta_mask = 0;
    app->status.bt.title[0] = '\0';
    app->status.bt.artist[0] = '\0';
    APP_LOGI("BT slave: disconnected");
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_VOLUME_CHANGED:
    app->status.bt.vol_per = evt->args.bt.vol.vol_per;
    app->status.bt.vol_abs = evt->args.bt.vol.vol_abs;
    APP_LOGI("BT slave: vol = %u%% (%u/127)", app->status.bt.vol_per,
             app->status.bt.vol_abs);
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_FORMAT_CHANGED:
    app->status.bt.sample_rate = evt->args.bt.fmt.sample_rate;
    app->status.bt.channels = evt->args.bt.fmt.channels;
    app->status.bt.bits = evt->args.bt.fmt.bits;
    APP_LOGI("BT slave: fmt = %lu Hz, %u ch, %u bit",
             (unsigned long)app->status.bt.sample_rate, app->status.bt.channels,
             app->status.bt.bits);
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_METADATA_CHANGED:
    app->status.bt.meta_mask = evt->args.bt.meta.meta_mask;
    strlcpy(app->status.bt.title, evt->args.bt.meta.title,
            sizeof(app->status.bt.title));
    strlcpy(app->status.bt.artist, evt->args.bt.meta.artist,
            sizeof(app->status.bt.artist));
    APP_LOGI("BT slave: meta title='%s' artist='%s'", app->status.bt.title,
             app->status.bt.artist);
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_AUDIO_STATE_CHANGED:
    app->status.bt.audio_state = evt->args.bt.audio_state;
    APP_LOGI("BT slave: audio_state=%u", app->status.bt.audio_state);
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_PIPE_STATE_CHANGED:
  case APP_EVT_BT_PIPE_FORMAT_CHANGED:
  case APP_EVT_BT_CMD_ACK:
    broadcast_reply(app, buf, len);
    break;

  case APP_EVT_BT_PIPE_ERROR:
  case APP_EVT_BT_CMD_ERR:
    app->diag.err_cnt++;
    APP_LOGW("BT slave error evt=%d", (int)evt->evt_id);
    broadcast_reply(app, buf, len);
    break;

  default:
    break;
  }
}

/* ====================================================================
 * 3. Task Main Loop
 * ==================================================================== */

static void app_task(void *arg) {
  app_t app = (app_t)arg;
  char buf[1024]; /* współdzielony bufor na stosie app_task */
  QueueSetMemberHandle_t active_member;

  while (!atomic_load(&app->destroy_req)) {
    active_member = xQueueSelectFromSet(app->qset, portMAX_DELAY);

    if (active_member == app->cmd_q) {
      app_cmd_t cmd;
      if (xQueueReceive(app->cmd_q, &cmd, 0) == pdTRUE) {
        handle_cmd(app, &cmd, buf, sizeof(buf));
      }
    } else if (active_member == app->evt_q) {
      app_evt_t evt;
      if (xQueueReceive(app->evt_q, &evt, 0) == pdTRUE) {
        handle_evt(app, &evt, buf, sizeof(buf));
      }
    }
  }

  APP_LOGI("APP task exiting...");
  vTaskDelete(NULL);
}

/* ====================================================================
 * 4. Public API
 * ==================================================================== */

app_err_t app_init(app_handle_storage_t *storage, const app_cfg_t *cfg,
                   app_t *out) {
  if (!storage || !cfg || !out) {
    return APP_ERR_INVALID_ARG;
  }

  struct app_s *app = (struct app_s *)storage;
  memset(app, 0, sizeof(*app));

  app->cfg = *cfg;
  atomic_init(&app->state, APP_STATE_INIT);
  atomic_init(&app->destroy_req, false);
  atomic_init(&app->ctrl_uart, cfg->ctrl_uart);

  app->cmd_q = xQueueCreateStatic(APP_CMD_QUEUE_LEN, sizeof(app_cmd_t),
                                  app->cmd_q_storage, &app->cmd_q_buf);
  app->evt_q = xQueueCreateStatic(APP_EVT_QUEUE_LEN, sizeof(app_evt_t),
                                  app->evt_q_storage, &app->evt_q_buf);

  app->qset = xQueueCreateSet(APP_CMD_QUEUE_LEN + APP_EVT_QUEUE_LEN);

  if (!app->cmd_q || !app->evt_q || !app->qset) {
    return APP_ERR_NO_MEM;
  }
  xQueueAddToSet(app->cmd_q, app->qset);
  xQueueAddToSet(app->evt_q, app->qset);

  app->task_core = APP_TASK_CORE;
  app->task_prio = APP_TASK_PRIO;
  app->task_h = xTaskCreateStaticPinnedToCore(
      app_task, "app_task", APP_TASK_STACK / sizeof(StackType_t), app,
      app->task_prio, app->task_stack, &app->task_tcb, app->task_core);

  if (!app->task_h) {
    return APP_ERR_NO_MEM;
  }

  APP_LOGI("APP created. Storage used: %u B of %u B",
           (unsigned)sizeof(struct app_s), APP_STORAGE_SIZE);

  *out = app;
  return APP_OK;
}

app_err_t app_destroy(app_t app) {
  if (!app) {
    return APP_ERR_INVALID_ARG;
  }

  atomic_store(&app->ctrl_uart, NULL);

  if (app->cfg.pipe) {
    pipe_stop(app->cfg.pipe);
  }

  atomic_store(&app->destroy_req, true);

  app_evt_t req = {.evt_id = APP_EVT_DESTROY_REQ};
  xQueueSend(app->evt_q, &req, 0);

  vTaskDelay(pdMS_TO_TICKS(500));

  if (app->qset) {
    vQueueDelete(app->qset);
  }
  if (app->cmd_q) {
    vQueueDelete(app->cmd_q);
  }
  if (app->evt_q) {
    vQueueDelete(app->evt_q);
  }
  memset(app, 0, sizeof(*app));

  return APP_OK;
}

app_err_t app_start_system(app_t app) {
  if (!app) {
    return APP_ERR_INVALID_ARG;
  }
  if (atomic_load(&app->state) != APP_STATE_INIT) {
    return APP_ERR_STATE;
  }
  APP_LOGI("Starting APP subsystems...");

  if (app->cfg.pipe) {
    pipe_err_t p_err = pipe_start(app->cfg.pipe);
    if (p_err != PIPE_OK) {
      APP_LOGE("Pipe start failed: %s", pipe_err_to_str(p_err));
      return APP_ERR_FAIL;
    }
  }

  if (app->cfg.wifi) {
    wifi_err_t w_err = wifi_start(app->cfg.wifi);
    if (w_err != WIFI_OK) {
      APP_LOGE("WiFi start failed: %d", w_err);
      return APP_ERR_FAIL;
    }
  }

  set_state(app, APP_STATE_IDLE);
  return APP_OK;
}

app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms) {
  if (!app || !cmd) {
    return APP_ERR_INVALID_ARG;
  }

  BaseType_t ret = xQueueSend(app->cmd_q, cmd, pdMS_TO_TICKS(timeout_ms));
  return (ret == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

app_err_t app_post_event(app_t app, const app_evt_t *evt) {
  if (!app || !evt) {
    return APP_ERR_INVALID_ARG;
  }
  BaseType_t ret = xQueueSend(app->evt_q, evt, 0);
  return (ret == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

/* ====================================================================
 * 5. Handles & Callbacks
 * ==================================================================== */

void app_set_handles(app_t app, struct wifi_s *wifi,
                     struct ctrl_srv_s *ctrl_srv, pipe_t pipe) {
  if (!app) {
    return;
  }
  app->cfg.wifi = wifi;
  app->cfg.ctrl_srv = ctrl_srv;
  app->cfg.pipe = pipe;
}

app_err_t app_set_ctrl_uart(app_t app, ctrl_uart_t ctrl_uart) {
  if (!app) {
    return APP_ERR_INVALID_ARG;
  }
  atomic_store(&app->ctrl_uart, ctrl_uart);
  return APP_OK;
}

void app_wifi_on_evt_cb(void *ctx, wifi_evt_t evt,
                        const wifi_evt_data_t *data) {
  (void)data;
  app_t app = (app_t)ctx;
  if (!app) {
    return;
  }

  app_evt_t app_evt = {0};
  app_evt.timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

  switch (evt) {
  case WIFI_EVT_GOT_IP:
    app_evt.evt_id = APP_EVT_WIFI_GOT_IP;
    break;
  case WIFI_EVT_LOST_IP:
    app_evt.evt_id = APP_EVT_WIFI_LOST_IP;
    break;
  case WIFI_EVT_DISCONNECTED:
    app_evt.evt_id = APP_EVT_WIFI_DISCONNECTED;
    break;
  case WIFI_EVT_CONNECTED:
  case WIFI_EVT_FAIL:
  default:
    return;
  }
  app_post_event(app, &app_evt);
}

void app_ctrl_srv_on_cmd_cb(void *ctx, const app_cmd_t *cmd) {
  app_send_cmd((app_t)ctx, cmd, 100);
}

void app_ctrl_srv_on_evt_cb(void *ctx, const app_evt_t *evt) {
  app_post_event((app_t)ctx, evt);
}

void app_ctrl_uart_on_cmd_cb(void *ctx, const app_cmd_t *cmd) {
  app_send_cmd((app_t)ctx, cmd, 100);
}

void app_ctrl_uart_on_evt_cb(void *ctx, const app_evt_t *evt) {
  app_t app = (app_t)ctx;
  if (!app || !evt) {
    return;
  }
  app_evt_t e = *evt;
  if (e.timestamp_ms == 0) {
    e.timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  }
  app_post_event(app, &e);
}

void app_pipe_on_evt_cb(void *ctx, const pipe_evt_t *evt) {
  app_t app = (app_t)ctx;
  if (!app || !evt) {
    return;
  }

  app_evt_t app_evt = {0};
  app_evt.timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

  switch (evt->id) {
  case PIPE_EVT_EOS:
    app_evt.evt_id = APP_EVT_AUDIO_EOS;
    break;
  case PIPE_EVT_ERROR:
    app_evt.evt_id = APP_EVT_AUDIO_ERROR;
    break;
  case PIPE_EVT_FORMAT_CHANGED:
    app_evt.evt_id = APP_EVT_AUDIO_FORMAT_CHANGED;
    break;
  case PIPE_EVT_STATE_CHANGED:
    app_evt.evt_id = APP_EVT_AUDIO_STATE_CHANGED;
    break;
  default:
    return;
  }

  app_post_event(app, &app_evt);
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
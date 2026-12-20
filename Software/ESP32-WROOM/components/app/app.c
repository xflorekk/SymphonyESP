/**
 * @file app.c
 */
#include "app.h"
#include "abt.h"
#include "app_config.h"
#include "app_proto.h"
#include "app_sys.h"
#include "ctrl_uart.h"

#include <stdatomic.h>
#include <string.h>

#ifndef APP_PROTO_TX_BUF_SIZE
#define APP_PROTO_TX_BUF_SIZE 512
#endif

struct app_s {
  app_cfg_t cfg;

  app_status_t status;

  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[APP_CMD_QUEUE_LEN * sizeof(app_cmd_t)];
  QueueHandle_t cmd_q;

  StaticQueue_t evt_q_buf;
  uint8_t evt_q_storage[APP_EVT_QUEUE_LEN * sizeof(app_evt_t)];
  QueueHandle_t evt_q;

  QueueSetHandle_t qset;

  StaticTask_t task_tcb;
  StackType_t task_stack[APP_TASK_STACK / sizeof(StackType_t)];
  TaskHandle_t task_h;

  uint32_t task_prio;
  uint32_t task_core;

  _Atomic abt_a2dp_state_t bt_state;
  _Atomic app_state_t app_state;
  _Atomic ctrl_uart_t ctrl_uart;
};

_Static_assert(sizeof(struct app_s) <= APP_STORAGE_SIZE,
               "increase APP_STORAGE_SIZE");

/* Helpers */

static void set_app_state(app_t app, app_state_t new) {
  app_state_t old = atomic_exchange(&app->app_state, new);
  if (old != new) {
    APP_LOGI("APP state: %d -> %d", old, new);
  }
}

static void set_bt_state(app_t app, abt_a2dp_state_t new) {
  abt_a2dp_state_t old = atomic_exchange(&app->bt_state, new);
  if (old != new) {
    APP_LOGI("BT state: %d -> %d", old, new);
  }
}

static bool meta_complete(const app_status_t *s) {
  const uint8_t need = APP_METADATA_TITLE_SET | APP_METADATA_ARTIST_SET;
  return (s->meta.meta_mask & need) == need;
}

static void uart_send_len(app_t app, const char *buf, int len) {
  ctrl_uart_t cu = atomic_load(&app->ctrl_uart);
  if (!cu) {
    return;
  }
  if (len <= 0) {
    APP_LOGW("proto serialize err: %s",
             app_proto_err_to_str((app_proto_err_t)len));
    return;
  }
  ctrl_uart_err_t err = ctrl_uart_send(cu, (const uint8_t *)buf, (size_t)len);
  if (err != CTRL_UART_OK) {
    APP_LOGW("ctrl_uart_send failed: %s", ctrl_uart_err_to_str(err));
  }
}

static void uart_send_evt(app_t app, const app_evt_t *evt, char *tx_buf,
                          size_t tx_cap) {
  if (!atomic_load(&app->ctrl_uart)) {
    return;
  }
  int n = app_proto_serialize_evt_ex(
      evt, &app->status, atomic_load(&app->app_state), tx_buf, tx_cap);
  uart_send_len(app, tx_buf, n);
}

/* Command handler */

static void handle_cmd(app_t app, const app_cmd_t *cmd, char *tx_buf,
                       size_t tx_cap) {
  switch (cmd->id) {
  case APP_CMD_PLAY: {
    if (!app->cfg.pipe) {
      APP_LOGE("play: no pipe configured");
      break;
    }
    if (app->status.format.sample_rate == 0 || app->status.format.bits == 0 ||
        app->status.format.channels == 0) {
      APP_LOGW("play: format not set yet, ignoring");
      break;
    }

    pipe_format_t fmt = {
        .sample_rate = app->status.format.sample_rate,
        .bits = app->status.format.bits,
        .channels = app->status.format.channels,
    };
    pipe_err_t perr = pipe_cmd_play(app->cfg.pipe, &fmt);
    if (perr != PIPE_OK) {
      APP_LOGE("pipe_cmd_play failed: %s", pipe_err_to_str(perr));
      break;
    }

    set_app_state(app, APP_STATE_RUNNING);
    app_evt_t e = {.id = APP_EVT_AUDIO_STATE_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    APP_LOGI("Play! (%lu Hz, %u ch, %u bit)", (unsigned long)fmt.sample_rate,
             fmt.channels, fmt.bits);
    break;
  }
  case APP_CMD_PAUSE: {
    if (app->cfg.pipe) {
      pipe_cmd_pause(app->cfg.pipe);
    }
    set_app_state(app, APP_STATE_STOPPED);
    app_evt_t e = {.id = APP_EVT_AUDIO_STATE_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    APP_LOGI("Pause!");
    break;
  }
  case APP_CMD_STOP: {
    if (app->cfg.pipe) {
      pipe_cmd_stop(app->cfg.pipe);
    }
    set_app_state(app, APP_STATE_STOPPED);
    app_evt_t e = {.id = APP_EVT_AUDIO_STATE_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    APP_LOGI("Stop!");
    break;
  }
  case APP_CMD_SET_AUDIO_FORMAT: {
    app->status.format.sample_rate = cmd->args.format.sample_rate;
    app->status.format.bits = cmd->args.format.bits;
    app->status.format.channels = cmd->args.format.channels;

    if (app->cfg.pipe && atomic_load(&app->app_state) == APP_STATE_RUNNING &&
        cmd->args.format.sample_rate != 0) {
      pipe_format_t fmt = {
          .sample_rate = cmd->args.format.sample_rate,
          .bits = cmd->args.format.bits,
          .channels = cmd->args.format.channels,
      };
      pipe_err_t perr = pipe_cmd_play(app->cfg.pipe, &fmt);
      if (perr != PIPE_OK) {
        APP_LOGW("format change: pipe reconfig failed: %s",
                 pipe_err_to_str(perr));
      }
    }

    app_evt_t e = {.id = APP_EVT_AUDIO_FORMAT_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case APP_CMD_CLEAR_METADATA: {
    memset(&app->status.meta, 0, sizeof(app->status.meta));
    break;
  }
  case APP_CMD_SET_METADATA_ARTIST: {
    strlcpy(app->status.meta.artist, cmd->args.meta.data,
            sizeof(app->status.meta.artist));
    app->status.meta.meta_mask |= APP_METADATA_ARTIST_SET;
    if (meta_complete(&app->status)) {
      app_evt_t e = {.id = APP_EVT_AUDIO_METADATA_CHANGED,
                     .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
      app_post_evt(app, &e);
    }
    break;
  }
  case APP_CMD_SET_METADATA_TITLE: {
    strlcpy(app->status.meta.title, cmd->args.meta.data,
            sizeof(app->status.meta.title));
    app->status.meta.meta_mask |= APP_METADATA_TITLE_SET;
    if (meta_complete(&app->status)) {
      app_evt_t e = {.id = APP_EVT_AUDIO_METADATA_CHANGED,
                     .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
      app_post_evt(app, &e);
    }
    break;
  }
  case APP_CMD_GET_METADATA: {
    if (!atomic_load(&app->ctrl_uart)) {
      break;
    }
    int n = app_proto_serialize_meta_resp(cmd->req_id, &app->status, tx_buf,
                                          tx_cap);
    uart_send_len(app, tx_buf, n);
    break;
  }
  case APP_CMD_SET_VOLUME: {
    if (cmd->args.volume > 100) {
      APP_LOGW("SET_VOLUME out of range: %u", cmd->args.volume);
      break;
    }
    app->status.audio.vol_per = cmd->args.volume;
    app->status.audio.vol_abs = (uint16_t)(cmd->args.volume * 127) / 100;
    app_evt_t e = {.id = APP_EVT_AUDIO_VOLUME_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case APP_CMD_GET_VOLUME: {
    if (!atomic_load(&app->ctrl_uart)) {
      break;
    }
    int n =
        app_proto_serialize_vol_resp(cmd->req_id, &app->status, tx_buf, tx_cap);
    uart_send_len(app, tx_buf, n);
    break;
  }
  case APP_CMD_GET_AUDIO_FORMAT: {
    if (!atomic_load(&app->ctrl_uart)) {
      break;
    }
    int n =
        app_proto_serialize_fmt_resp(cmd->req_id, &app->status, tx_buf, tx_cap);
    uart_send_len(app, tx_buf, n);
    break;
  }
  case APP_CMD_BT_STOP:
  case APP_CMD_BT_START:
    // TODO
    break;
  default:
    APP_LOGW("command not registered=%d", cmd->id);
    break;
  }
}

/* Event handler */

static void handle_evt(app_t app, const app_evt_t *evt, char *tx_buf,
                       size_t tx_cap) {
  switch (evt->id) {
  case APP_EVT_BT_CONNECTING:
    APP_LOGI("EVT: BT connecting (t=%lu)", (unsigned long)evt->timestamp_ms);
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_BT_CONNECTED:
    APP_LOGI("EVT: BT connected");
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_BT_DISCONNECTING:
    APP_LOGI("EVT: BT disconnecting");
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_BT_DISCONNECTED:
    APP_LOGI("EVT: BT disconnected");
    if (app->cfg.pipe) {
      pipe_cmd_stop(app->cfg.pipe);
    }
    set_app_state(app, APP_STATE_IDLE);
    memset(&app->status.meta, 0, sizeof(app->status.meta));
    memset(&app->status.format, 0, sizeof(app->status.format));
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_AUDIO_VOLUME_CHANGED:
    APP_LOGI("EVT: volume = %u%% (%u/127)", app->status.audio.vol_per,
             app->status.audio.vol_abs);
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_AUDIO_FORMAT_CHANGED:
    APP_LOGI("EVT: format = %lu Hz, %u ch, %u bit",
             (unsigned long)app->status.format.sample_rate,
             app->status.format.channels, app->status.format.bits);
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_AUDIO_METADATA_CHANGED:
    APP_LOGI("EVT: metadata title='%s' artist='%s'", app->status.meta.title,
             app->status.meta.artist);
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_AUDIO_STATE_CHANGED:
    APP_LOGI("EVT: audio state = %d", (int)atomic_load(&app->app_state));
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_PIPELINE_STATE_CHANGED:
  case APP_EVT_PIPELINE_FORMAT_CHANGED:
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  case APP_EVT_PIPELINE_ERROR:
    APP_LOGE("EVT: pipeline error");
    set_app_state(app, APP_STATE_STOPPED);
    uart_send_evt(app, evt, tx_buf, tx_cap);
    break;
  default:
    APP_LOGW("event not registered=%d", evt->id);
    break;
  }
}

/* Main task */

static void app_task(void *arg) {
  app_t app = (app_t)arg;
  char tx_buf[APP_PROTO_TX_BUF_SIZE]; /* alokacja raz na stosie taska */

  while (1) {
    QueueSetMemberHandle_t active =
        xQueueSelectFromSet(app->qset, portMAX_DELAY);
    if (!active) {
      continue;
    }
    if (active == app->cmd_q) {
      app_cmd_t cmd;
      if (xQueueReceive(app->cmd_q, &cmd, 0) == pdTRUE) {
        handle_cmd(app, &cmd, tx_buf, sizeof(tx_buf));
      }
    } else if (active == app->evt_q) {
      app_evt_t evt;
      if (xQueueReceive(app->evt_q, &evt, 0) == pdTRUE) {
        handle_evt(app, &evt, tx_buf, sizeof(tx_buf));
      }
    }
  }
}

/* API */

app_err_t app_init(app_handle_storage_t *storage, const app_cfg_t *cfg,
                   app_t *out) {
  if (!storage || !cfg || !out) {
    return APP_ERR_INVALID_ARG;
  }

  struct app_s *app = (struct app_s *)storage;
  memset(app, 0, sizeof(*app));

  app->cfg = *cfg;
  atomic_init(&app->app_state, APP_STATE_INIT);
  atomic_init(&app->bt_state, 0);
  atomic_init(&app->ctrl_uart, cfg->ctrl_uart);

  app->cmd_q = xQueueCreateStatic(APP_CMD_QUEUE_LEN, sizeof(app_cmd_t),
                                  app->cmd_q_storage, &app->cmd_q_buf);
  app->evt_q = xQueueCreateStatic(APP_EVT_QUEUE_LEN, sizeof(app_evt_t),
                                  app->evt_q_storage, &app->evt_q_buf);
  app->qset = xQueueCreateSet(APP_CMD_QUEUE_LEN + APP_EVT_QUEUE_LEN);

  if (!app->cmd_q || !app->evt_q || !app->qset) {
    if (app->qset) {
      vQueueDelete(app->qset);
    }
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
    vQueueDelete(app->qset);
    return APP_ERR_NO_MEM;
  }

  APP_LOGI("APP created. Storage used: %u B of %u B",
           (unsigned)sizeof(struct app_s), APP_STORAGE_SIZE);

  *out = app;
  return APP_OK;
}

app_err_t app_set_ctrl_uart(app_t app, ctrl_uart_t cu) {
  if (!app) {
    return APP_ERR_INVALID_ARG;
  }
  atomic_store(&app->ctrl_uart, cu);
  return APP_OK;
}

app_err_t app_start_system(app_t app) {
  if (!app) {
    return APP_ERR_INVALID_ARG;
  }
  if (atomic_load(&app->app_state) != APP_STATE_INIT) {
    return APP_ERR_STATE;
  }
  APP_LOGI("Starting APP subsystems");

  if (app->cfg.pipe) {
    pipe_err_t p_err = pipe_system_start(app->cfg.pipe);
    if (p_err != PIPE_OK) {
      APP_LOGE("pipe start failed: %s", pipe_err_to_str(p_err));
      return APP_ERR_FAIL;
    }
  }

  if (app->cfg.abt) {
    abt_err_t a_err = abt_start(app->cfg.abt);
    if (a_err != ABT_OK) {
      APP_LOGE("BT start failed: %d", a_err);
      return APP_ERR_FAIL;
    }
  }

  set_app_state(app, APP_STATE_IDLE);
  return APP_OK;
}

app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms) {
  if (!app || !cmd) {
    return APP_ERR_INVALID_ARG;
  }
  BaseType_t ret = xQueueSend(app->cmd_q, cmd, pdMS_TO_TICKS(timeout_ms));
  return (ret == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

app_err_t app_post_evt(app_t app, const app_evt_t *evt) {
  if (!app || !evt) {
    return APP_ERR_INVALID_ARG;
  }
  BaseType_t ret = xQueueSend(app->evt_q, evt, 0);
  return (ret == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

/* BT callback (runtime kontekst stosu BT) */

void app_bt_on_evt_cb(void *ctx, const abt_event_t *evt) {
  if (!ctx || !evt) {
    return;
  }
  app_t app = (app_t)ctx;

  switch (evt->evt_id) {
  case ABT_EVENT_BT_CONNECTING: {
    app_evt_t e = {.id = APP_EVT_BT_CONNECTING,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case ABT_EVENT_BT_CONNECTED: {
    app_evt_t e = {.id = APP_EVT_BT_CONNECTED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case ABT_EVENT_BT_DISCONNECTING: {
    app_evt_t e = {.id = APP_EVT_BT_DISCONNECTING,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case ABT_EVENT_BT_DISCONNECTED: {
    app_evt_t e = {.id = APP_EVT_BT_DISCONNECTED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case ABT_EVENT_AUDIO_VOLUME_CHANGED: {
    uint8_t vol_per = (uint8_t)((evt->args.audio.volume * 100) / 127);
    app_cmd_t c = {
        .id = APP_CMD_SET_VOLUME,
        .origin = APP_CMD_ORIGIN_BT,
        .args.volume = vol_per,
    };
    app_send_cmd(app, &c, 0);
    break;
  }
  case ABT_EVENT_AUDIO_FORMAT_CHANGED: {
    app_cmd_t c = {
        .id = APP_CMD_SET_AUDIO_FORMAT,
        .origin = APP_CMD_ORIGIN_BT,
        .args.format =
            {
                .sample_rate = evt->args.audio.sample_rate,
                .channels = evt->args.audio.channels,
                .bits = evt->args.audio.bits,
            },
    };
    app_send_cmd(app, &c, 0);
    break;
  }
  case ABT_EVENT_AUDIO_METADATA_CHANGED: {
    if (evt->args.meta.title[0] != '\0') {
      app_cmd_t c = {
          .id = APP_CMD_SET_METADATA_TITLE,
          .origin = APP_CMD_ORIGIN_BT,
      };
      strlcpy(c.args.meta.data, evt->args.meta.title, sizeof(c.args.meta.data));
      app_send_cmd(app, &c, 0);
    }
    if (evt->args.meta.artist[0] != '\0') {
      app_cmd_t c = {
          .id = APP_CMD_SET_METADATA_ARTIST,
          .origin = APP_CMD_ORIGIN_BT,
      };
      strlcpy(c.args.meta.data, evt->args.meta.artist,
              sizeof(c.args.meta.data));
      app_send_cmd(app, &c, 0);
    }
    break;
  }
  case ABT_EVENT_AUDIO_TRACK_CHANGED: {
    app_cmd_t c = {.id = APP_CMD_CLEAR_METADATA, .origin = APP_CMD_ORIGIN_BT};
    app_send_cmd(app, &c, 0);
    break;
  }
  case ABT_EVENT_AUDIO_STREAM_STARTED: {
    app_cmd_t c = {.id = APP_CMD_PLAY, .origin = APP_CMD_ORIGIN_BT};
    app_send_cmd(app, &c, 0);
    break;
  }
  case ABT_EVENT_AUDIO_STREAM_STOPPED: {
    app_cmd_t c = {.id = APP_CMD_STOP, .origin = APP_CMD_ORIGIN_BT};
    app_send_cmd(app, &c, 0);
    break;
  }
  default:
    APP_LOGW("BT event not registered in APP: %d", evt->evt_id);
    break;
  }
}

void app_pipe_on_evt_cb(void *ctx, const pipe_evt_t *evt) {
  if (!ctx || !evt) {
    return;
  }
  app_t app = (app_t)ctx;

  switch (evt->id) {
  case PIPE_EVT_STATE_CHANGED: {
    APP_LOGI("pipe state: %s", pipe_state_to_str(evt->args.state));
    app_evt_t e = {.id = APP_EVT_PIPELINE_STATE_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case PIPE_EVT_FORMAT_CHANGED: {
    APP_LOGI("pipe format: %lu Hz, %u ch, %u bit",
             (unsigned long)evt->args.format.sample_rate,
             evt->args.format.channels, evt->args.format.bits);
    app_evt_t e = {.id = APP_EVT_PIPELINE_FORMAT_CHANGED,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  case PIPE_EVT_ERROR: {
    APP_LOGE("pipe error: %d", (int)evt->args.err);
    app_evt_t e = {.id = APP_EVT_PIPELINE_ERROR,
                   .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS};
    app_post_evt(app, &e);
    break;
  }
  default:
    APP_LOGW("pipe event not registered: %d", (int)evt->id);
    break;
  }
}

void app_ctrl_uart_on_cmd_cb(void *ctx, const app_cmd_t *cmd) {
  if (!ctx || !cmd) {
    return;
  }
  app_t app = (app_t)ctx;
  app_send_cmd(app, cmd, 100);
}
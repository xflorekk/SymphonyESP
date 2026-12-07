/**
 * @file app.c
 * @note APP - mediator
 * has control (uses API) over following components:
 * - TODO:WIFI (wifi API)
 * - TODO:CTRL (srv/uart)
 * - TODO:PIPELINE (pipeline API)
 */

#include "app.h"
#include "app_config.h"
#include "app_proto.h"
#include "app_sys.h"
#include "ctrl_srv.h"
#include "wifi.h"
#include <freertos/idf_additions.h>
#include <portmacro.h>
#include <stdatomic.h>
#include <string.h>

/**
 * @brief Private APP struct definition
 */
struct app_s {
  /* TODO: na etapie dodawania komponentów utworzyć pola z uchwytami*/
  app_cfg_t cfg;

  _Atomic app_state_id_t state;
  _Atomic bool destroy_req;

  /* Queues and static buffers */
  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[APP_CMD_QUEUE_LEN * sizeof(app_cmd_t)];
  QueueHandle_t cmd_q;

  StaticQueue_t evt_q_buf;
  uint8_t evt_q_storage[APP_EVT_QUEUE_LEN * sizeof(app_evt_t)];
  QueueHandle_t evt_q;

  QueueSetHandle_t qset;

  /* Task and its static stack*/
  StaticTask_t task_tcb;
  StackType_t task_stack[APP_TASK_STACK / (sizeof(StackType_t))];
  TaskHandle_t task_h;

  uint32_t task_prio; /* See app_config.h */
  uint32_t task_core; /* See app_config.h */

  /* Diagnostics*/
  app_diag_t diag;
  app_status_t status;
};

_Static_assert(sizeof(struct app_s) <= APP_STORAGE_SIZE,
               "increase APP_STORAGE_SIZE");

/*
 * 1. Helper functions
 */
static void set_state(app_t app, app_state_id_t new_state) {
  app_state_id_t old = atomic_exchange(&app->state, new_state);
  if (old != new_state) {
    APP_LOGI("State:  %d -> %d", old, new_state);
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

/*
 * 2. Handlers for commands and events
 */
static void handle_cmd(app_t app, const app_cmd_t *cmd) {
  char buf[1024];
  int len;

  switch (cmd->cmd_id) {
  case APP_CMD_GET_STATUS:
    len = app_proto_serialize_status(&app->status, buf, sizeof(buf));
    unicast_reply(app, cmd, buf, len);
    break;

  case APP_CMD_SET_VOLUME: {
    app->status.audio.volume = cmd->args.audio.volume;
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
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
    app->status.tcp_stream.codec = cmd->args.tcp_stream.codec;
    app->status.tcp_stream.port = cmd->args.tcp_stream.port;
    strlcpy(app->status.tcp_stream.host, cmd->args.tcp_stream.host,
            sizeof(app->status.tcp_stream.host));
    app->status.tcp_stream.active = true;

    /* WYWOŁANIE API PIPELINE */
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    unicast_reply(app, cmd, buf, len);
    app_evt_t evt = {
        .evt_id = APP_EVT_AUDIO_SOURCE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &evt);
    APP_LOGI("play tcp stream req...");
    break;
  }
  case APP_CMD_PLAY_NET_RADIO: {
    app->status.net_radio.codec = cmd->args.net_radio.codec;
    strlcpy(app->status.net_radio.url, cmd->args.net_radio.url,
            sizeof(app->status.net_radio.url));

    // API PIPEPLINE
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    unicast_reply(app, cmd, buf, len);
    app_evt_t evt = {
        .evt_id = APP_EVT_AUDIO_SOURCE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &evt);
    APP_LOGI("play net radio req...");
    break;
  }
  case APP_CMD_STOP:
    /* API PIPELINE - STOP */
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    unicast_reply(app, cmd, buf, len);
    APP_LOGI("stop req...");
    break;

  case APP_CMD_PAUSE:
    /* API PIPELINE - PAUSE */
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    unicast_reply(app, cmd, buf, len);
    APP_LOGI("pause req...");
    break;
  case APP_CMD_RESUME:
    /* API PIPELINE - RESUME */
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    unicast_reply(app, cmd, buf, len);
    APP_LOGI("resume req...");
    break;

  default:
    len = app_proto_serialize_err(NULL, APP_PROTO_ERR_UNKNOWN_CMD, buf,
                                  sizeof(buf));
    unicast_reply(app, cmd, buf, sizeof(len));
    break;
  }
}

static void handle_evt(app_t app, const app_evt_t *evt) {
  char buf[1024];
  int len = app_proto_serialize_evt(evt, buf, sizeof(buf));

  switch (evt->evt_id) {
  case APP_EVT_WIFI_GOT_IP:
    APP_LOGI("Got IP, starting server...");
    // start network tasks, do not broadcast
    ctrl_srv_start(app->cfg.ctrl_srv);
    break;
  case APP_EVT_WIFI_DISCONNECTED:
    APP_LOGI("WiFi Disconnected, stopping server...");
    // stop network tasks,
    ctrl_srv_stop(app->cfg.ctrl_srv);
    break;
  case APP_EVT_CTRL_SRV_NEW_CLIENT:
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;
  case APP_EVT_CTRL_SRV_DELETE_CLIENT:
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;
  case APP_EVT_AUDIO_VOLUME_CHANGED:
    if (len > 0) {
      broadcast_reply(app, buf, len);
    }
    break;
  case APP_EVT_AUDIO_SOURCE_CHANGED:
    APP_LOGI("Source changed!");
    // TODO: add app_proto.c implementation for that event
    break;

  default:
    break;
  }
}

/*
 * 3. Task Main Loop
 */
static void app_task(void *arg) {
  app_t app = (app_t)arg;
  QueueSetMemberHandle_t active_member;

  while (!atomic_load(&app->destroy_req)) {
    active_member = xQueueSelectFromSet(app->qset, portMAX_DELAY);

    if (active_member == app->cmd_q) {
      app_cmd_t cmd;
      if (xQueueReceive(app->cmd_q, &cmd, 0) == pdTRUE) {
        handle_cmd(app, &cmd);
      }
    } else if (active_member == app->evt_q) {
      app_evt_t evt;
      if (xQueueReceive(app->evt_q, &evt, 0) == pdTRUE) {
        handle_evt(app, &evt);
      }
    }
  }

  APP_LOGI("APP task exiting...");
  vTaskDelete(NULL);
}

/*
 * 4. Public API
 */
app_err_t app_init(app_handle_storage_t *storage, const app_cfg_t *cfg,
                   app_t *out) {
  if (!storage || !cfg || !out) {
    return APP_ERR_INVALID_ARG;
  }

  struct app_s *app = (struct app_s *)storage;
  memset(app, 0, sizeof(app));

  app->cfg = *cfg;
  atomic_init(&app->state, APP_STATE_INIT);
  atomic_init(&app->destroy_req, false);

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

  atomic_store(&app->destroy_req, true);

  app_evt_t req = {.evt_id = APP_EVT_DESTROY_REQ};
  xQueueSend(app->evt_q, &req, 0);

  // TODO: change in the future (sem aproach)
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
  memset(app, 0, sizeof(app));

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

  // TODO: add subsystem startup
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

/*
 * 5. Handles ...
 */
void app_set_handles(app_t app, struct wifi_s *wifi,
                     struct ctrl_srv_s *ctrl_srv) {
  app->cfg.wifi = wifi;
  app->cfg.ctrl_srv = ctrl_srv;
}

void app_wifi_on_evt_cb(void *ctx, wifi_evt_t evt,
                        const wifi_evt_data_t *data) {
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
    // TODO: add handle_event
    app_evt.evt_id = APP_EVT_WIFI_LOST_IP;
    return;
  case WIFI_EVT_CONNECTED:
    return;
  case WIFI_EVT_FAIL:
    return;
  case WIFI_EVT_DISCONNECTED:
    app_evt.evt_id = APP_EVT_WIFI_DISCONNECTED;
    break;
  default:
    return;
  }
  app_post_event(app, &app_evt);
}

void app_ctrl_srv_on_cmd_cb(void *ctx, const app_cmd_t *cmd) {
  app_send_cmd(ctx, cmd, 100);
}

void app_ctrl_srv_on_evt_cb(void *ctx, const app_evt_t *evt) {
  app_post_event(ctx, evt);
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
  default:
    return "UNKNOWN";
  }
}
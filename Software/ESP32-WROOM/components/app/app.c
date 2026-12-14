#include "app.h"
#include "abt.h"
#include "app_config.h"
#include "app_sys.h"
#include "include/app.h"
#include "include/app_sys.h"

#include <stdatomic.h>

struct app_s {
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

  // TODO: add atomic state variables
  _Atomic abt_a2dp_state_t bt_state;
  _Atomic app_state_t app_state;
};

_Static_assert(sizeof(struct app_s) <= APP_STORAGE_SIZE,
               "increase APP_STORAGE_SIZE");

/* Helper functions */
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

/* Handlers for commands and events */

static void handle_cmd(app_t app, const app_cmd_t *cmd) {
  char buf[1024];
  int len;

  switch (cmd->id) {
  case APP_CMD_PLAY: {
    // TODO: pipeline PLAY
    // if origin != BT: call BT API
    set_app_state(app, APP_STATE_RUNNING);
    app_evt_t a_evt = {
        .id = APP_EVT_AUDIO_STATE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_evt(app, &a_evt);
    APP_LOGI("Play!");
    break;
  }
  case APP_CMD_PAUSE: {
    // TODO: pipeline PAUSE
    // if origin != BT: call BT API
    set_app_state(app, APP_STATE_STOPPED);
    app_evt_t a_evt = {
        .id = APP_EVT_AUDIO_STATE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    APP_LOGI("Pause!");
    break;
  }
  case APP_CMD_STOP: {
    // TODO: pipeline STOP
    // if origin != BT: call BT API
    set_app_state(app, APP_STATE_STOPPED);
    app_evt_t a_evt = {
        .id = APP_EVT_AUDIO_STATE_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    APP_LOGI("Stop!");
    break;
  }
  case APP_CMD_CLEAR_METADATA: {
    // TODO: memset 0, clear mask
    memset(app->status.meta, 0, sizeof(app->status.meta));
    break;
  }
  case APP_CMD_SET_METADATA_ARTIST: {
    // TODO: save metadata
    // if mask complete emit event
    strlcpy(app->status.meta.artist, cmd->args.meta.data,
            sizeof(app->status.meta.artist));
    app->status.meta.meta_mask |= 0x01;
    if (app->status.meta.meta_mask == 0x03) {
      app_evt_t a_evt = {
          .id = APP_EVT_AUDIO_METADATA_CHANGED,
          .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
      };
      app_post_evt(app, &a_evt);
    }
    break;
  }
  case APP_CMD_SET_METADATA_TITLE: {
    strlcpy(app->status.meta.title, cmd->args.meta.data,
            sizeof(app->status.meta.title));
    app->status.meta.meta_mask |= 0x02;
    if (app->status.meta.meta_mask == 0x03) {
      app_evt_t a_evt = {
          .id = APP_EVT_AUDIO_METADATA_CHANGED,
          .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
      };
      app_post_evt(app, &a_evt);
    }
    break;
  }
  case APP_CMD_GET_METADATA: {
    // if mask complete, reply
    if (app->status.meta.meta_mask == 0x03) {
      // Send Reply
    }
    break;
  }
  case APP_CMD_SET_VOLUME: {
    app->status.audio.vol_per = cmd->args.volume;
    app->status.audio.vol_abs = (uint16_t)(cmd->args.volume * 127) / 100;

    app_evt_t a_evt = {
        .id = APP_EVT_AUDIO_VOLUME_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_evt(app, &a_evt);
    break;
  }
  case APP_CMD_GET_VOLUME: {
    // reply with volume
    break;
  }
  case APP_CMD_SET_AUDIO_FORMAT: {
    app->status.format = cmd->args.format;
    app_evt_t a_evt = {
        .id = APP_EVT_AUDIO_FORMAT_CHANGED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_evt(app, &a_evt);
    break;
  }
  default:
    APP_LOGW("command not registered=%d", cmd->id);
    break;
  }
}

static void handle_evt(app_t app, const app_evt_t *evt) {
  char buf[1024];
  int len;

  switch (evt->id) {
  case APP_EVT_AUDIO_FORMAT_CHANGED: {
    break;
  }
  case APP_EVT_AUDIO_METADATA_CHANGED: {
    break;
  }
  case APP_EVT_AUDIO_STATE_CHANGED: {
    break;
  }
  case APP_EVT_AUDIO_VOLUME_CHANGED: {
    break;
  }
  case APP_EVT_BT_CONNECTING: {
    break;
  }
  case APP_EVT_BT_CONNECTED: {
    break;
  }
  case APP_EVT_BT_DISCONNECTING: {
    break;
  }
  case APP_EVT_BT_DISCONNECTED: {
    break;
  }

  default:
    APP_LOGW("event not registered=%d", evt->id);
    return;
  }
}

/* Main APP task*/
static void app_task(void *arg) {
  app_t app = (app_t)arg;
  QueueSetMemberHandle_t active_member;

  while (1) {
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

/* API */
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

app_err_t app_start_system(app_t app) {
  if (!app) {
    return APP_ERR_INVALID_ARG;
  }
  if (atomic_load(&app->app_state) != APP_STATE_INIT) {
    return APP_ERR_STATE;
  }
  APP_LOGI("Starting APP subsystems");

  if (app->cfg.abt) {
    abt_err_t a_err = abt_start(abt);
    if (a_err != ABT_OK) {
      APP_LOGE("BT start failed: %d", a_err)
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

app_err_t app_post_event(app_t app, const app_evt_t *evt) {
  if (!app || !evt) {
    return APP_ERR_INVALID_ARG;
  }
  BaseType_t ret = xQueueSend(app->evt_q, evt, 0);
  return (ret == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

/* System callbacks */

void app_bt_on_evt_cb(void *ctx, const abt_event_t *evt) {
  app_t app = (app_t)ctx;
  if (!app) {
    return;
  }
  swtich(evt->evt_id) {
  case ABT_EVENT_BT_CONNECTING: {
    app_evt_t a_evt = {
        .id = APP_EVT_BT_CONNECTING,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &a_evt);
    break;
  }
  case ABT_EVENT_BT_CONNECTED: {
    app_evt_t a_evt = {
        .id = APP_EVT_BT_CONNECTED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &a_evt);
    break;
  }
  case ABT_EVENT_BT_DISCONNECTED: {
    app_evt_t a_evt = {
        .id = APP_EVT_BT_DISCONNECTED,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &a_evt);
    break;
  }
  case ABT_EVENT_BT_DISCONNECTING: {
    app_evt_t a_evt = {
        .id = APP_EVT_BT_DISCONNECTING,
        .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
    };
    app_post_event(app, &a_evt);
    break;
  }
  case ABT_EVENT_AUDIO_VOLUME_CHANGED: {
    uint8_t volume_per = (evt->args.audio.volume * 100) / 127;
    app_cmd_t a_cmd = {
        .id = APP_CMD_SET_VOLUME,
        .volume = volume_per,
    };
    app_send_cmd(app, &a_cmd, 0);
    break;
  }
  case ABT_EVENT_AUDIO_FORMAT_CHANGED: {
    app_cmd_t a_cmd = {
        .id = APP_CMD_SET_VOLUME,
        .format =
            {
                .sample_rate = evt->args.audio.sample_rate,
                .channels = evt->args.audio.channels,
                .bits = evt->args.audio.bits,
            },
    };
    app_send_cmd(app, &a_cmd, 0);
    break;
  }
  case ABT_EVENT_AUDIO_METADATA_CHANGED: {
    app_cmd_t a_cmd = {0};

    app_cm if (evt->args.meta.title[0] != '\0') {
      a_cmd.id = APP_CMD_SET_METADATA_TITLE;
      strlcpy(a_cmd.meta.data, evt->args.meta.title, sizeof(a_cmd.meta.data));
    }
    else if (evt->args.meta.artist[0] != '\0') {
      a_cmd.id = APP_CMD_SET_METADATA_ARTIST;
      strlcpy(a_cmd.meta.data, evt->args.meta.artist, sizeof(a_cmd.meta.data));
    }
    app_send_cmd(app, &a_cmd, 0);
    break;
  }
  case ABT_EVENT_AUDIO_TRACK_CHANGED: {
    app_cmd_t a_cmd = {
        .id = APP_CMD_CLEAR_METADATA,
    };
    app_send_cmd(app, &a_cmd, 0);
    break;
  }
  case ABT_EVENT_AUDIO_STREAM_STARTED: {
    app_cmd_t a_cmd = {
        .id = APP_CMD_PLAY,
        .origin = APP_ORIGIN_BT,
    };
    app_send_cmd(app, &a_cmd, 0);
    break;
  }
  case ABT_EVENT_AUDIO_STREAM_STOPPED: {
    app_cmd_t a_cmd = {
        .id = APP_CMD_STOP,
        .origin = APP_ORIGIN_BT,
    };
    app_send_cmd(app, &a_cmd, 0);
    break;
  }
  default:
    APP_LOGW("BT event not registered in APP");
    break;
  }
}
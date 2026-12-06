#include "app.h"
#include "app_config.h"
#include "app_proto.h"
#include "ctrl_srv.h"
#include "wifi.h"
#include <stdatomic.h>
#include <string.h>

/* ====================================================================
 * 1. Prywatna struktura APP (z buforami statycznymi)
 * ==================================================================== */
struct app_s {
  app_cfg_t cfg;

  _Atomic app_state_t state;
  _Atomic bool destroy_req;

  // Kolejki i ich statyczne bufory
  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[APP_CMD_QUEUE_LEN * sizeof(app_cmd_t)];
  QueueHandle_t cmd_q;

  StaticQueue_t evt_q_buf;
  uint8_t evt_q_storage[APP_EVT_QUEUE_LEN * sizeof(app_evt_t)];
  QueueHandle_t evt_q;

  QueueSetHandle_t qset;

  // Task i jego statyczny stos
  StaticTask_t task_tcb;
  StackType_t task_stack[APP_TASK_STACK / sizeof(StackType_t)];
  TaskHandle_t task_h;

  /* śledzenie błędów dla SAFE state */
  uint32_t err_cnt;
  uint32_t last_err_ms;
};

_Static_assert(sizeof(struct app_s) <= APP_STORAGE_SIZE,
               "APP_STORAGE_SIZE too small!");

/* ====================================================================
 * 2. Funkcje pomocnicze
 * ==================================================================== */
static void app_set_state(app_t app, app_state_t new_state) {
  app_state_t old = atomic_exchange(&app->state, new_state);
  if (old != new_state) {
    APP_LOGI("State: %d -> %d", old, new_state);
  }
}

// Tymczasowo printf, docelowo ctrl_srv_send()
static void app_reply(app_t app, const app_cmd_t *cmd, const char *json,
                      int len) {
  if (len > 0 && cmd->client_fd >= 0 && app->cfg.srv) {
    ctrl_srv_send_to(app->cfg.srv, cmd->client_fd, json, len);
  }
}

/* ====================================================================
 * 3. Obsługa komend i zdarzeń
 * ==================================================================== */
static void handle_cmd(app_t app, const app_cmd_t *cmd) {
  char buf[256];
  int len;

  if (atomic_load(&app->state) == APP_STATE_SAFE && cmd->id != APP_CMD_STOP) {
    len = app_proto_serialize_err(cmd, APP_PROTO_ERR_RANGE, buf, sizeof(buf));
    app_reply(app, cmd, buf, len); // <-- Dodany app
    return;
  }

  switch (cmd->id) {
  case APP_CMD_GET_STATUS:
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    app_reply(app, cmd, buf, len);
    break;

  case APP_CMD_STOP:
    app_set_state(app, APP_STATE_IDLE);
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    app_reply(app, cmd, buf, len);
    break;

  case APP_CMD_PLAY_TCPSTREAM:
    APP_LOGI("Cmd PLAY_TCP: %s:%d", cmd->args.tcp.host, cmd->args.tcp.port);
    app_set_state(app, APP_STATE_CONNECTING);
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    app_reply(app, cmd, buf, len);
    break;

  default:
    len = app_proto_serialize_err(cmd, APP_PROTO_ERR_UNKNOWN_CMD, buf,
                                  sizeof(buf));
    app_reply(app, cmd, buf, len);
    break;
  }
}

static void handle_evt(app_t app, const app_evt_t *evt) {
  char buf[256];
  int len = app_proto_serialize_evt(evt, buf, sizeof(buf));

  // 1. Broadcast do wszystkich podłączonych klientów
  if (len > 0 && app->cfg.srv) {
    ctrl_srv_send_all(app->cfg.srv, buf, len);
  }

  // 2. Reakcja na stan pipeline'u
  if (evt->id == APP_EVT_PIPE_STATE_CHANGED) {
    if (evt->data.pipe.state == PIPE_STATE_RUNNING) {
      app_set_state(app, APP_STATE_PLAYING);
    } else if (evt->data.pipe.state == PIPE_STATE_ERROR) {
      app_set_state(app, APP_STATE_ERROR);
    }
  }
  // 3. Reakcja na WiFi (usunięto duplikat)
  else if (evt->id == APP_EVT_WIFI_STATUS) {
    if (evt->data.wifi.connected) {
      APP_LOGI("WiFi connected, starting TCP server...");
      if (app->cfg.srv) {
        ctrl_srv_start(app->cfg.srv);
      }
    } else {
      APP_LOGI("WiFi disconnected, stopping TCP server...");
      if (app->cfg.srv) {
        ctrl_srv_stop(app->cfg.srv);
      }
    }
  }
}

/* ====================================================================
 * 4. Główna pętla taska
 * ==================================================================== */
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

/* ====================================================================
 * 5. Publiczne API
 * ==================================================================== */

app_err_t app_create(app_handle_storage_t *storage, const app_cfg_t *cfg,
                     app_t *out) {
  if (!storage || !cfg || !out)
    return APP_ERR_INVALID_ARG;

  // 1. Rzutowanie statycznej pamięci na strukturę
  struct app_s *app = (struct app_s *)storage;
  memset(app, 0, sizeof(*app));

  app->cfg = *cfg;
  atomic_init(&app->state, APP_STATE_INIT);
  atomic_init(&app->destroy_req, false);

  // 2. Statyczne kolejki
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

  // 3. Statyczny task
  app->task_h = xTaskCreateStaticPinnedToCore(
      app_task, "app_task", APP_TASK_STACK / sizeof(StackType_t), app,
      cfg->task_prio, app->task_stack, &app->task_tcb, cfg->task_core);

  if (!app->task_h) {
    return APP_ERR_NO_MEM;
  }

  APP_LOGI("APP created. Storage used: %u B of %u B",
           (unsigned)sizeof(struct app_s), APP_STORAGE_SIZE);

  *out = app;
  return APP_OK;
}

app_err_t app_destroy(app_t app) {
  if (!app)
    return APP_ERR_INVALID_ARG;

  atomic_store(&app->destroy_req, true);

  // Pobudka dla taska (wysyłamy puste zdarzenie, aby przerwać
  // xQueueSelectFromSet)
  app_evt_t dummy = {.id = APP_EVT_SAFE_ENTERED};
  xQueueSend(app->evt_q, &dummy, 0);

  vTaskDelay(pdMS_TO_TICKS(50)); // Czekamy na zakończenie taska

  if (app->qset)
    vQueueDelete(app->qset);
  if (app->cmd_q)
    vQueueDelete(app->cmd_q);
  if (app->evt_q)
    vQueueDelete(app->evt_q);

  return APP_OK;
}

app_err_t app_start(app_t app) {
  if (!app)
    return APP_ERR_INVALID_ARG;
  if (atomic_load(&app->state) != APP_STATE_INIT)
    return APP_ERR_STATE;

  APP_LOGI("Starting APP subsystems...");

  // 1. Uruchamiamy WiFi
  if (app->cfg.wifi) {
    wifi_err_t w_err = wifi_start(app->cfg.wifi);
    if (w_err != WIFI_OK) {
      APP_LOGE("WiFi start failed: %d", w_err);
      return APP_ERR_FAIL;
    }
  }

  // 2. Tutaj z czasem dodamy:
  // if (app->cfg.srv) ctrl_srv_start(app->cfg.srv);

  app_set_state(app, APP_STATE_IDLE);
  return APP_OK;
}

// USUNIĘTO MUTEX - kolejka jest thread-safe!
app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms) {
  if (!app || !cmd)
    return APP_ERR_INVALID_ARG;

  BaseType_t rc = xQueueSend(app->cmd_q, cmd, pdMS_TO_TICKS(timeout_ms));
  return (rc == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

// Zamiast udostępniać uchwyt kolejki, dajemy bezpieczne API
app_err_t app_post_event(app_t app, const app_evt_t *evt) {
  if (!app || !evt)
    return APP_ERR_INVALID_ARG;

  // Zdarzenia są ważniejsze niż komendy, nie chcemy ich gubić.
  // W krytycznym wypadku można użyć portMAX_DELAY, ale 10ms to dobry
  // kompromis.
  BaseType_t rc = xQueueSend(app->evt_q, evt, pdMS_TO_TICKS(10));
  return (rc == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

app_state_t app_get_state(app_t app) {
  return app ? atomic_load(&app->state) : APP_STATE_INIT;
}

void app_set_handles(app_t app, struct wifi_s *wifi, struct ctrl_srv_s *srv) {
  app->cfg.wifi = wifi;
  app->cfg.srv = srv;
}

// Tłumaczenie zdarzeń WiFi na APP
void app_handle_wifi_event(void *ctx, wifi_evt_t evt,
                           const wifi_evt_data_t *data) {
  app_t app = (app_t)ctx;
  if (!app)
    return;

  app_evt_t a_evt = {0};
  a_evt.ts_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

  if (evt == WIFI_EVT_GOT_IP) {
    a_evt.id = APP_EVT_WIFI_STATUS;
    a_evt.data.wifi.connected = true;
  } else if (evt == WIFI_EVT_DISCONNECTED || evt == WIFI_EVT_FAIL ||
             evt == WIFI_EVT_LOST_IP) {
    a_evt.id = APP_EVT_WIFI_STATUS;
    a_evt.data.wifi.connected = false;
  } else {
    return;
  }
  app_post_event(app, &a_evt);
}

// Tłumaczenie komend TCP na APP
void app_handle_srv_cmd(void *ctx, const app_cmd_t *cmd) {
  app_t app = (app_t)ctx;
  if (app) {
    app_send_cmd(app, cmd, 100);
  }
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
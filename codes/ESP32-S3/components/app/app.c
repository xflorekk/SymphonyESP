#include "app.h"
#include "app_config.h"
#include "app_proto.h"
#include <stdatomic.h>
#include <string.h>

/* ====================================================================
 * 1. Prywatna struktura APP
 * ==================================================================== */
struct app_s {
  app_cfg_t cfg;

  _Atomic app_state_t state; /* atomowy stan systemu */
  _Atomic bool destroy_req;  /* flaga do bezpiecznego ubijania taska */

  QueueHandle_t cmd_q;
  QueueHandle_t evt_q;
  QueueSetHandle_t qset;
  SemaphoreHandle_t api_mutex;
  TaskHandle_t task_h;

  /* śledzenie błędów dla SAFE state */
  uint32_t err_cnt;
  uint32_t last_err_ms;
};

/* ====================================================================
 * 2. Funkcje pomocnicze
 * ==================================================================== */

/* Zmiana stanu z logowaniem */
static void app_set_state(app_t app, app_state_t new_state) {
  app_state_t old = atomic_exchange(&app->state, new_state);
  if (old != new_state) {
    APP_LOGI("State: %d -> %d", old, new_state);
  }
}

/* Wysyłanie odpowiedzi do klienta.
 * TODO: Zastąpić wywołaniem ctrl_srv_send() / ctrl_uart_send() */
static void app_reply(const app_cmd_t *cmd, const char *json, int len) {
  if (len > 0) {
    APP_LOGI("Reply to fd %d: %s", cmd->client_fd, json);
  }
}

/* ====================================================================
 * 3. Obsługa komend (Maszyna Stanów)
 * ==================================================================== */
static void handle_cmd(app_t app, const app_cmd_t *cmd) {
  char buf[256];
  int len;

  // Walidacja stanu (np. nie można grać, gdy jesteśmy w SAFE)
  if (atomic_load(&app->state) == APP_STATE_SAFE && cmd->id != APP_CMD_STOP) {
    len = app_proto_serialize_err(cmd, APP_PROTO_ERR_RANGE, buf, sizeof(buf));
    app_reply(cmd, buf, len);
    return;
  }

  switch (cmd->id) {
  case APP_CMD_GET_STATUS:
    // Na razie tylko potwierdzenie
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    app_reply(cmd, buf, len);
    break;

  case APP_CMD_STOP:
    // TODO: Wywołać pipeline_cmd_stop()
    app_set_state(app, APP_STATE_IDLE);
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    app_reply(cmd, buf, len);
    break;

  case APP_CMD_PLAY_TCPSTREAM:
    APP_LOGI("Cmd PLAY_TCP: %s:%d", cmd->args.tcp.host, cmd->args.tcp.port);
    // TODO: Wywołać pipeline_cmd_play()
    app_set_state(app, APP_STATE_CONNECTING);
    len = app_proto_serialize_ok(cmd, buf, sizeof(buf));
    app_reply(cmd, buf, len);
    break;

  default:
    len = app_proto_serialize_err(cmd, APP_PROTO_ERR_UNKNOWN_CMD, buf,
                                  sizeof(buf));
    app_reply(cmd, buf, len);
    break;
  }
}

/* ====================================================================
 * 4. Obsługa zdarzeń z pipeline'u
 * ==================================================================== */
static void handle_evt(app_t app, const app_evt_t *evt) {
  char buf[256];
  int len = app_proto_serialize_evt(evt, buf, sizeof(buf));

  // TODO: Wysłać broadcast do wszystkich klientów przez ctrl_srv_broadcast()
  if (len > 0) {
    APP_LOGI("Broadcast evt: %s", buf);
  }

  // Aktualizacja stanu APP na podstawie zdarzeń z pipeline'u
  if (evt->id == APP_EVT_PIPE_STATE_CHANGED) {
    // mapowanie stanów pipeline -> stanów APP
    if (evt->data.pipe.state == PIPE_STATE_RUNNING) {
      app_set_state(app, APP_STATE_PLAYING);
    } else if (evt->data.pipe.state == PIPE_STATE_ERROR) {
      app_set_state(app, APP_STATE_ERROR);
    }
  }
}

/* ====================================================================
 * 5. Główna pętla taska (APP Task)
 * ==================================================================== */
static void app_task(void *arg) {
  app_t app = (app_t)arg;
  QueueSetMemberHandle_t active_member;

  while (!atomic_load(&app->destroy_req)) {
    // Czekamy na komendę LUB zdarzenie (bez limitu czasu)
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
 * 6. Publiczne API
 * ==================================================================== */

app_err_t app_create(const app_cfg_t *cfg, app_t *out) {
  if (!cfg || !out)
    return APP_ERR_INVALID_ARG;

  struct app_s *app = heap_caps_calloc(1, sizeof(*app), MALLOC_CAP_INTERNAL);
  if (!app)
    return APP_ERR_NO_MEM;

  app->cfg = *cfg;
  atomic_init(&app->state, APP_STATE_INIT);
  atomic_init(&app->destroy_req, false);

  app->cmd_q = xQueueCreate(cfg->cmd_queue_len, sizeof(app_cmd_t));
  app->evt_q = xQueueCreate(cfg->evt_queue_len, sizeof(app_evt_t));
  app->api_mutex = xSemaphoreCreateMutex();
  app->qset = xQueueCreateSet(cfg->cmd_queue_len + cfg->evt_queue_len);

  if (!app->cmd_q || !app->evt_q || !app->api_mutex || !app->qset) {
    app_destroy(app);
    return APP_ERR_NO_MEM;
  }

  xQueueAddToSet(app->cmd_q, app->qset);
  xQueueAddToSet(app->evt_q, app->qset);

  BaseType_t rc =
      xTaskCreatePinnedToCore(app_task, "app_task", cfg->task_stack, app,
                              cfg->task_prio, &app->task_h, cfg->task_core);
  if (rc != pdPASS) {
    app_destroy(app);
    return APP_ERR_NO_MEM;
  }

  app_set_state(app, APP_STATE_IDLE);
  *out = app;
  return APP_OK;
}

app_err_t app_destroy(app_t app) {
  if (!app)
    return APP_ERR_INVALID_ARG;

  atomic_store(&app->destroy_req, true);

  // Wysłanie "pobudki" do taska, aby mógł sprawdzić flagę destroy_req
  if (app->cmd_q)
    xQueueSend(app->cmd_q, &(app_cmd_t){.id = APP_CMD_GET_STATUS}, 0);

  vTaskDelay(pdMS_TO_TICKS(50)); // Czekamy na zakończenie taska

  if (app->qset)
    vQueueDelete(app->qset);
  if (app->cmd_q)
    vQueueDelete(app->cmd_q);
  if (app->evt_q)
    vQueueDelete(app->evt_q);
  if (app->api_mutex)
    vSemaphoreDelete(app->api_mutex);

  heap_caps_free(app);
  return APP_OK;
}

app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms) {
  if (!app || !cmd)
    return APP_ERR_INVALID_ARG;

  if (xSemaphoreTake(app->api_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
    return APP_ERR_TIMEOUT;
  }

  BaseType_t rc = xQueueSend(app->cmd_q, cmd, pdMS_TO_TICKS(timeout_ms));
  xSemaphoreGive(app->api_mutex);

  return (rc == pdTRUE) ? APP_OK : APP_ERR_TIMEOUT;
}

QueueHandle_t app_get_cmd_queue(app_t app) { return app ? app->cmd_q : NULL; }

QueueHandle_t app_get_evt_queue(app_t app) { return app ? app->evt_q : NULL; }

app_state_t app_get_state(app_t app) {
  return app ? atomic_load(&app->state) : APP_STATE_INIT;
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
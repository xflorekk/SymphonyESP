#ifndef APP_H
#define APP_H

#include "app_cmd.h"
#include "app_config.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  APP_OK = 0,
  APP_ERR_INVALID_ARG = -1,
  APP_ERR_NO_MEM = -2,
  APP_ERR_STATE = -3,
  APP_ERR_TIMEOUT = -4,
  APP_ERR_FAIL = -5,
} app_err_t;

/* Opaque handles – decyzja (a): app.h nie ciągnie ctrl_srv.h / ctrl_uart.h */
struct pipeline_s;
struct ctrl_srv_s;
struct ctrl_uart_s;
struct wifi_mgr_s;

typedef struct app_s *app_t;

typedef struct {
  /* Uchwyty podsystemów (tworzone w main.c, wstrzykiwane tutaj) */
  struct pipeline_s *pipeline;
  struct ctrl_srv_s *srv;
  struct ctrl_uart_s *uart;
  struct wifi_mgr_s *wifi;

  /* Kolejki */
  size_t cmd_queue_len;
  size_t evt_queue_len;

  /* Task */
  uint32_t task_stack;
  uint32_t task_prio;
  int task_core;

  /* Timeouty */
  uint32_t default_cmd_timeout_ms;

  /* SAFE state */
  uint32_t safe_enter_err_threshold; /*!< np. 3 błędy */
  uint32_t safe_enter_window_ms;     /*!< w oknie np. 5000 ms */
} app_cfg_t;

app_err_t app_create(const app_cfg_t *cfg, app_t *out);
app_err_t app_destroy(app_t app);

/** Bezpieczne wysłanie komendy spoza APP (mutex + kolejka). */
app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms);

/** Dla ctrl_srv / ctrl_uart – podłączenie do kolejki wejściowej. */
QueueHandle_t app_get_cmd_queue(app_t app);

/** Dla pipeline event_cb / wifi_mgr – podłączenie do kolejki zdarzeń. */
QueueHandle_t app_get_evt_queue(app_t app);

app_state_t app_get_state(app_t app); /* atomowo */

const char *app_err_to_str(app_err_t err);

#ifdef __cplusplus
}
#endif
#endif /* APP_H */
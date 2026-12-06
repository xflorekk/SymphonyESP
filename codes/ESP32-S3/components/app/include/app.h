#ifndef APP_H
#define APP_H

#include "app_cmd.h"
#include "app_config.h"
#include "pipeline.h"
#include "wifi.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Rozmiar pamięci na całą strukturę APP.
 * Musi być >= sizeof(struct app_s). Sprawdzane przez _Static_assert w app.c.
 * Wartość 16384 (16 KB) jest bezpieczna: stos (8KB) + kolejki + zmienne. */
#define APP_STORAGE_SIZE (32 * 1024)

typedef struct {
  uint8_t _opaque[APP_STORAGE_SIZE];
} __attribute__((aligned(8))) app_handle_storage_t;

typedef enum {
  APP_OK = 0,
  APP_ERR_INVALID_ARG = -1,
  APP_ERR_NO_MEM = -2,
  APP_ERR_STATE = -3,
  APP_ERR_TIMEOUT = -4,
  APP_ERR_FAIL = -5,
} app_err_t;

/* Opaque handles */
struct pipeline_s;
struct ctrl_srv_s;
struct ctrl_uart_s;
struct wifi_s;

typedef struct app_s *app_t;

typedef struct {
  /* Uchwyty podsystemów (tworzone w main.c, wstrzykiwane tutaj) */
  struct pipeline_s *pipe;
  struct ctrl_srv_s *srv;
  struct ctrl_uart_s *uart;
  struct wifi_s *wifi;

  /* Task (bez stack_size, bo to już makro w app_config.h) */
  uint32_t task_prio;
  int task_core;

  /* Timeouty */
  uint32_t default_cmd_timeout_ms;

  /* SAFE state */
  uint32_t safe_enter_err_threshold;
  uint32_t safe_enter_window_ms;
} app_cfg_t;

/* API */

/* Zmiana sygnatury: przyjmuje storage */
app_err_t app_create(app_handle_storage_t *storage, const app_cfg_t *cfg,
                     app_t *out);
app_err_t app_destroy(app_t app);

app_err_t app_start(app_t app);

app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms);
app_err_t app_post_event(app_t app, const app_evt_t *evt);
app_state_t app_get_state(app_t app);
const char *app_err_to_str(app_err_t err);

void app_set_handles(app_t app, struct wifi_s *wifi, struct ctrl_srv_s *srv,
                     struct pipeline_s *pipe);
void app_handle_wifi_event(void *ctx, wifi_evt_t evt,
                           const wifi_evt_data_t *data);
void app_handle_srv_cmd(void *ctx, const app_cmd_t *cmd);
void app_handle_pipe_event(const pipeline_event_t *evt, void *user_ctx);

#ifdef __cplusplus
}
#endif
#endif /* APP_H */
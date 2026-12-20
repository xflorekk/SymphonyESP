/**
 * @file app.h
 * @brief Główny mediator aplikacji (WIFI <-> CTRL_SRV <-> CTRL_UART <-> PIPE).
 */
#ifndef APP_H
#define APP_H

#include "app_config.h"
#include "app_sys.h"
#include "ctrl_uart.h"
#include "pipe.h"
#include "wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Storage size for APP struct (app_s), in bytes.
 */
#define APP_STORAGE_SIZE (24 * 1024)

typedef struct {
  uint8_t _opaque[APP_STORAGE_SIZE];
} __attribute__((aligned(8))) app_handle_storage_t;

typedef enum {
  APP_OK = 0,               /*!< Success. */
  APP_ERR_INVALID_ARG = -1, /*!< Argument is invalid, e.g. NULL. */
  APP_ERR_TIMEOUT = -2,     /*!< Timeout. */
  APP_ERR_NO_MEM = -3,
  APP_ERR_STATE = -4,
  APP_ERR_FAIL = -5,
} app_err_t;

typedef struct app_s *app_t;

typedef struct {
  struct wifi_s *wifi;
  struct ctrl_srv_s *ctrl_srv;
  ctrl_uart_t ctrl_uart; /* Przy bezpiecznej kolejności startu przekaż NULL i
                            użyj app_set_ctrl_uart() */
  pipe_t pipe;
} app_cfg_t;

typedef struct {
  uint32_t err_cnt;
  uint32_t cmd_cnt;
  uint32_t evt_cnt;
} app_diag_t;

/* ---- API ---- */

app_err_t app_init(app_handle_storage_t *storage, const app_cfg_t *cfg,
                   app_t *out);

app_err_t app_destroy(app_t app);

app_err_t app_start_system(app_t app);

app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms);

app_err_t app_post_event(app_t app, const app_evt_t *evt);

/* ---- Subsystem handles & callbacks ---- */

void app_set_handles(app_t app, struct wifi_s *wifi,
                     struct ctrl_srv_s *ctrl_srv, pipe_t pipe);

app_err_t app_set_ctrl_uart(app_t app, ctrl_uart_t ctrl_uart);

void app_wifi_on_evt_cb(void *ctx, wifi_evt_t evt, const wifi_evt_data_t *data);

void app_ctrl_srv_on_cmd_cb(void *ctx, const app_cmd_t *cmd);

void app_ctrl_srv_on_evt_cb(void *ctx, const app_evt_t *evt);

void app_ctrl_uart_on_cmd_cb(void *ctx, const app_cmd_t *cmd);

void app_ctrl_uart_on_evt_cb(void *ctx, const app_evt_t *evt);

void app_pipe_on_evt_cb(void *ctx, const pipe_evt_t *evt);

const char *app_err_to_str(app_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* APP_H */
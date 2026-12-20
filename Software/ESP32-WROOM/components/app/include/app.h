/*
 * @file app.h
 * @brief APP for BT module
 */
#ifndef APP_H
#define APP_H

#include "abt.h"
#include "app_config.h"
#include "app_sys.h"
#include "ctrl_uart.h"
#include "pipe.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_STORAGE_SIZE (16 * 1024)

typedef struct {
  uint8_t _opaque[APP_STORAGE_SIZE];
} __attribute__((aligned(8))) app_handle_storage_t;

typedef struct app_s *app_t;

typedef enum {
  APP_OK = 0,               /*!< Success. */
  APP_ERR_INVALID_ARG = -1, /*!< Argument is invalid, e.g. NULL. */
  APP_ERR_TIMEOUT = -2,     /*!< Timeout. */
  APP_ERR_NO_MEM = -3,
  APP_ERR_STATE = -4,
  APP_ERR_FAIL = -5,
} app_err_t;

typedef struct {
  abt_t abt;
  pipe_t pipe;
  ctrl_uart_t ctrl_uart;
} app_cfg_t;

app_err_t app_init(app_handle_storage_t *storage, const app_cfg_t *cfg,
                   app_t *out);

app_err_t app_start_system(app_t app);

app_err_t app_set_ctrl_uart(app_t app, ctrl_uart_t cu);

app_err_t app_send_cmd(app_t app, const app_cmd_t *cmd, uint32_t timeout_ms);

app_err_t app_post_evt(app_t app, const app_evt_t *evt);

void app_bt_on_evt_cb(void *ctx, const abt_event_t *evt);

void app_pipe_on_evt_cb(void *ctx, const pipe_evt_t *evt);

void app_ctrl_uart_on_cmd_cb(void *ctx, const app_cmd_t *cmd);

#ifdef __cplusplus
}
#endif

#endif /* APP_H */
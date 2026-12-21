/**
 * @file app.h
 * @brief Opaque handle, lifecycle, handle binding and subsystem callbacks.
 *
 * @note app_send_cmd / app_post_evt are intentionally private to app.c.
 *       Subsystems push commands/events exclusively via the registered
 *       callbacks below. WROOM is a UART slave (events only, no commands).
 */
#ifndef APP_H
#define APP_H

#include "app_cmd.h"
#include "app_config.h"
#include "app_evt.h"
#include "pipe.h"
#include "wifi.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations to avoid circular #include with ctrl component */
struct ctrl_srv_s;
struct ctrl_uart_s;

typedef struct app_s *app_t;

typedef struct {
  uint8_t _opaque[APP_STORAGE_SIZE];
} __attribute__((aligned(8))) app_storage_handle_t;

typedef enum {
  APP_OK = 0,
  APP_ERR_INVALID_ARG = -1,
  APP_ERR_NO_MEM = -2,
  APP_ERR_STATE = -3,
  APP_ERR_TIMEOUT = -4,
  APP_ERR_FAIL = -5,
} app_err_t;

typedef struct {
  wifi_t wifi;                   /*!< Optional; may be NULL and set later */
  struct ctrl_srv_s *ctrl_srv;   /*!< Optional; may be NULL and set later */
  struct ctrl_uart_s *ctrl_uart; /*!< Optional; may be NULL and set later */
  pipe_t pipe;                   /*!< Optional; may be NULL and set later */
} app_cfg_t;

/* ---- Lifecycle API ---- */

app_err_t app_init(app_storage_handle_t *storage, const app_cfg_t *cfg,
                   app_t *out);

app_err_t app_destroy(app_t app);

app_err_t app_start_system(app_t app);

/* ---- Subsystem handle binding (for safe init ordering in main.c) ---- */

app_err_t app_set_handles(app_t app, wifi_t wifi, struct ctrl_srv_s *ctrl_srv,
                          pipe_t pipe);

app_err_t app_set_ctrl_uart(app_t app, struct ctrl_uart_s *ctrl_uart);

/* ---- Subsystem callbacks (registered in subsystem *_cfg_t structs) ---- */

void app_wifi_on_evt_cb(void *ctx, wifi_evt_t evt, const wifi_evt_data_t *data);

void app_ctrl_srv_on_cmd_cb(void *ctx, const app_cmd_t *cmd);

void app_ctrl_srv_on_evt_cb(void *ctx, const app_evt_t *evt);

void app_ctrl_uart_on_evt_cb(void *ctx, const app_evt_t *evt);

void app_pipe_on_evt_cb(void *ctx, const pipe_evt_t *evt);

const char *app_err_to_str(app_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* APP_H */

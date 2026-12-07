/**
 * @file app.h
 * @note
 */

#ifndef APP_H
#define APP_H

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "app_sys.h"
#include "wifi.h"

/**
 * Storage size for APP struct (app_s), in bytes.
 */
#define APP_STORAGE_SIZE (16 * 1024)

typedef struct {
  uint8_t _opaque[APP_STORAGE_SIZE];
} __attribute__((aligned(8))) app_handle_storage_t;

typedef enum {
  APP_OK = 0,               /*!< Success.*/
  APP_ERR_INVALID_ARG = -1, /*!< Argument is invalid, e.g. NULL.*/
  APP_ERR_TIMEOUT = -2,     /*!< Timeout.*/
  APP_ERR_NO_MEM = -3,
  APP_ERR_STATE = -4,
  APP_ERR_FAIL = -5,
} app_err_t;

/**
 * @brief Handle is opaque.
 */
typedef struct app_s *app_t;

typedef struct {
  /* Subsystems (components) handles, injected here */
  struct wifi_s *wifi;
  struct ctrl_srv_s *ctrl_srv;
  /* Default values for task setup, timeouts are set in app_config.h */
} app_cfg_t;

typedef struct {
  /* TODO: add diagnostics, depending on what is needed */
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

/* ---- Subsystem handles ---- */
// TODO: in future add for CTRL, WIFI, PIPELINE
void app_set_handles(app_t app, struct wifi_s *wifi, struct ctrl_srv_s *ctrl_srv);

void app_wifi_on_evt_cb(void *ctx, wifi_evt_t evt,
                           const wifi_evt_data_t *data);

void app_ctrl_srv_on_cmd_cb(void *ctx, const app_cmd_t *cmd);

void app_ctrl_srv_on_evt_cb(void *ctx, const app_evt_t *evt);

#ifdef __cplusplus
}
#endif

#endif /* APP_H */
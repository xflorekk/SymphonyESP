#ifndef CTRL_SRV_H
#define CTRL_SRV_H

#include "app_cmd.h"
#include "ctrl_srv_config.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  CTRL_SRV_OK = 0,
  CTRL_SRV_ERR_INVALID_ARG = -1,
  CTRL_SRV_ERR_FAIL = -2,
  CTRL_SRV_ERR_NO_MEM = -3,
  CTRL_SRV_ERR_ALREADY_STARTED = -4,
  CTRL_SRV_ERR_NOT_STARTED = -5,
} ctrl_srv_err_t;

typedef struct ctrl_srv_s *ctrl_srv_t;

/* Callback, gdy przyjdzie poprawna komenda JSON */
typedef void (*ctrl_srv_on_cmd_cb_t)(void *user_ctx, const app_cmd_t *cmd);

typedef struct {
  uint8_t _opaque[CTRL_SRV_STORAGE_SIZE];
} __attribute__((aligned(8))) ctrl_srv_handle_storage_t;

typedef struct {
  uint16_t port;
  uint8_t max_clients;
  uint32_t idle_timeout_ms; /* 0 = wyłączone, np. 60000 = 60 sekund */
  ctrl_srv_on_cmd_cb_t on_cmd;
  void *user_ctx;
} ctrl_srv_cfg_t;

typedef struct {
  uint32_t total_connections;
  uint32_t current_clients;
  uint32_t rx_bytes;
  uint32_t tx_bytes;
  uint32_t rx_lines;
  uint32_t dropped_lines;
} ctrl_srv_diag_t;

ctrl_srv_err_t ctrl_srv_init(ctrl_srv_handle_storage_t *storage,
                             const ctrl_srv_cfg_t *cfg, ctrl_srv_t *out);
ctrl_srv_err_t ctrl_srv_start(ctrl_srv_t srv);
ctrl_srv_err_t ctrl_srv_stop(ctrl_srv_t srv);

/* Wysyłanie odpowiedzi (dla APP) */
ctrl_srv_err_t ctrl_srv_send_to(ctrl_srv_t srv, int fd, const char *data,
                                size_t len);
ctrl_srv_err_t ctrl_srv_send_all(ctrl_srv_t srv, const char *data, size_t len);

ctrl_srv_err_t ctrl_srv_get_diag(ctrl_srv_t srv, ctrl_srv_diag_t *out);
ctrl_srv_err_t ctrl_srv_reset_diag(ctrl_srv_t srv);

const char *ctrl_srv_err_to_str(ctrl_srv_err_t err);

#ifdef __cplusplus
}
#endif
#endif /* CTRL_SRV_H */
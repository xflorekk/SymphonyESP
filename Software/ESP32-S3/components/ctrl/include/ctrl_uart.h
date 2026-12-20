/**
 * @file ctrl_uart.h
 */
#ifndef CTRL_UART_H
#define CTRL_UART_H

#include "app_proto.h"
#include "ctrl_config.h"
#include "uart.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CTRL_UART_STORAGE_SIZE (8 * 1024)

typedef struct {
  uint8_t _opaque[CTRL_UART_STORAGE_SIZE];
} __attribute__((aligned(8))) ctrl_uart_storage_handle_t;

typedef struct ctrl_uart_s *ctrl_uart_t;

typedef enum {
  CTRL_UART_OK = 0,
  CTRL_UART_ERR_INVALID_ARG = -1,
  CTRL_UART_ERR_NO_MEM = -2,
  CTRL_UART_ERR_TIMEOUT = -3,
  CTRL_UART_ERR_STATE = -4,
  CTRL_UART_ERR_FAIL = -5,
} ctrl_uart_err_t;

/* W ctrl_uart.h: */
typedef void (*ctrl_uart_on_cmd_cb_t)(void *user_ctx, const app_cmd_t *cmd);
typedef void (*ctrl_uart_on_evt_cb_t)(void *user_ctx, const app_evt_t *evt);

typedef struct {
  uart_t uart;
  ctrl_uart_on_cmd_cb_t on_cmd; /* może być NULL */
  ctrl_uart_on_evt_cb_t on_evt; /* na S3: app_ctrl_uart_on_evt_cb */
  void *user_ctx;
} ctrl_uart_cfg_t;

typedef struct {
  uint32_t rx_lines;
  uint32_t rx_parse_err;
  uint32_t rx_overflow;
  uint32_t cmd_sent_ok;
  uint32_t cmd_send_err;
  uint32_t tx_frames;
  uint32_t tx_err;
} ctrl_uart_diag_t;

ctrl_uart_err_t ctrl_uart_init(ctrl_uart_storage_handle_t *storage,
                               const ctrl_uart_cfg_t *cfg, ctrl_uart_t *out);

ctrl_uart_err_t ctrl_uart_destroy(ctrl_uart_t cu);

ctrl_uart_err_t ctrl_uart_send(ctrl_uart_t cu, const uint8_t *data, size_t len);

ctrl_uart_err_t ctrl_uart_get_diag(ctrl_uart_t cu, ctrl_uart_diag_t *out);

ctrl_uart_err_t ctrl_uart_reset_diag(ctrl_uart_t cu);

const char *ctrl_uart_err_to_str(ctrl_uart_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* CTRL_UART_H */
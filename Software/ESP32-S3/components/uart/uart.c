/**
 * @file uart.c
 */
#include "uart.h"
#include "uart_config.h"
#include <stdint.h>
#include <string.h>

struct uart_s {
  uart_cfg_t cfg;
  uart_diag_t diag;
};

_Static_assert(sizeof(struct uart_s) <= UART_STORAGE_SIZE,
               "increase UART_STORAGE_SIZE");

uart_err_t uart_init(uart_storage_handle_t *storage, const uart_cfg_t *cfg,
                     uart_t *out) {
  if (!storage || !cfg || !out) {
    return UART_ERR_INVALID_ARG;
  }
  *out = NULL;

  /* ESP-IDF requires: RX > UART_HW_FIFO_LEN, TX == 0 or TX > UART_HW_FIFO_LEN.
   */
  if (cfg->rx_buf_size <= SOC_UART_FIFO_LEN) {
    UART_LOGE("rx_buf_size (%u) must be > %d", (unsigned)cfg->rx_buf_size,
              SOC_UART_FIFO_LEN);
    return UART_ERR_INVALID_ARG;
  }
  if (cfg->tx_buf_size != 0 && cfg->tx_buf_size <= SOC_UART_FIFO_LEN) {
    UART_LOGE("tx_buf_size (%u) must be 0 or > %d", (unsigned)cfg->tx_buf_size,
              SOC_UART_FIFO_LEN);
    return UART_ERR_INVALID_ARG;
  }

  struct uart_s *u = (struct uart_s *)storage;
  memset(u, 0, sizeof(*u));

  u->cfg = *cfg;

  uart_config_t uart_cfg = {
      .baud_rate = (int)u->cfg.baud_rate,
      .data_bits = u->cfg.data_bits,
      .parity = u->cfg.parity,
      .stop_bits = u->cfg.stop_bits,
      .flow_ctrl = u->cfg.flow_ctrl,
      .rx_flow_ctrl_thresh = 122,
      .source_clk = UART_SCLK_DEFAULT,
  };
  if (uart_param_config(u->cfg.port, &uart_cfg) != ESP_OK) {
    UART_LOGE("uart_param_config failed (port=%d)", (int)u->cfg.port);
    return UART_ERR_FAIL;
  }
  if (uart_set_pin(u->cfg.port, u->cfg.tx_gpio, u->cfg.rx_gpio, u->cfg.rts_gpio,
                   u->cfg.cts_gpio) != ESP_OK) {
    UART_LOGE("uart_set_pin failed (port=%d)", (int)u->cfg.port);
    return UART_ERR_FAIL;
  }
  if (uart_driver_install(u->cfg.port, u->cfg.rx_buf_size, u->cfg.tx_buf_size,
                          0, NULL, 0) != ESP_OK) {
    UART_LOGE("uart_driver_install failed (port=%d)", (int)u->cfg.port);
    return UART_ERR_FAIL;
  }

  *out = u;
  return UART_OK;
}

uart_err_t uart_destroy(uart_t u) {
  if (!u) {
    return UART_ERR_INVALID_ARG;
  }
  if (uart_driver_delete(u->cfg.port) != ESP_OK) {
    return UART_ERR_FAIL;
  }
  if (uart_set_pin(u->cfg.port, -1, -1, -1, -1) != ESP_OK) {
    return UART_ERR_FAIL;
  }
  memset(u, 0, sizeof(*u));
  return UART_OK;
}

uart_err_t uart_flush_rx_buf(uart_t u) {
  if (!u) {
    return UART_ERR_INVALID_ARG;
  }
  if (uart_flush_input(u->cfg.port) != ESP_OK) {
    return UART_ERR_FAIL;
  }
  return UART_OK;
}

uart_err_t uart_wait_tx_complete(uart_t u, uint32_t timeout_ms) {
  if (!u) {
    return UART_ERR_INVALID_ARG;
  }
  TickType_t timeout_ticks =
      (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
  if (uart_wait_tx_done(u->cfg.port, timeout_ticks) != ESP_OK) {
    return UART_ERR_TIMEOUT;
  }
  return UART_OK;
}

uart_err_t uart_write(uart_t u, const uint8_t *data, size_t len,
                      size_t *written, uint32_t timeout_ms) {
  if (!u || !data || !written) {
    return UART_ERR_INVALID_ARG;
  }
  *written = 0;
  if (len == 0) {
    return UART_OK;
  }

  int n = uart_write_bytes(u->cfg.port, data, len);
  if (n < 0) {
    u->diag.tx_err_cnt++;
    return UART_ERR_FAIL;
  }
  u->diag.tx_bytes += (uint32_t)n;
  *written = (size_t)n;
  if (*written < len) {
    return UART_ERR_FAIL;
  }

  if (timeout_ms == 0) {
    return UART_OK;
  }
  return uart_wait_tx_complete(u, timeout_ms);
}

uart_err_t uart_get_rx_buffered(uart_t u, size_t *out_len) {
  if (!u || !out_len) {
    return UART_ERR_INVALID_ARG;
  }
  if (uart_get_buffered_data_len(u->cfg.port, out_len) != ESP_OK) {
    return UART_ERR_FAIL;
  }
  return UART_OK;
}

uart_err_t uart_read(uart_t u, uint8_t *out, size_t cap, size_t *read,
                     uint32_t timeout_ms) {

  if (!u || !out || !read) {
    return UART_ERR_INVALID_ARG;
  }
  *read = 0;
  if (cap == 0) {
    return UART_OK;
  }

  TickType_t timeout_ticks =
      (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
  int n = uart_read_bytes(u->cfg.port, out, cap, timeout_ticks);
  if (n < 0) {
    u->diag.rx_err_cnt++;
    return UART_ERR_FAIL;
  }
  if (n == 0) {
    u->diag.timeout_cnt++;
    return UART_ERR_TIMEOUT;
  }
  u->diag.rx_bytes += (uint32_t)n;
  *read = (size_t)n;
  return UART_OK;
}

uart_err_t uart_reconfig_baudrate(uart_t u, uint32_t new_rate) {
  if (!u || new_rate == 0) {
    return UART_ERR_INVALID_ARG;
  }
  if (uart_wait_tx_done(u->cfg.port, pdMS_TO_TICKS(100)) != ESP_OK) {
    return UART_ERR_TIMEOUT;
  }
  if (uart_set_baudrate(u->cfg.port, new_rate) != ESP_OK) {
    return UART_ERR_FAIL;
  }
  u->cfg.baud_rate = new_rate;
  return UART_OK;
}

uart_err_t uart_get_diag(uart_t u, uart_diag_t *out) {
  if (!u || !out) {
    return UART_ERR_INVALID_ARG;
  }
  *out = u->diag;
  return UART_OK;
}

uart_err_t uart_reset_diag(uart_t u) {
  if (!u) {
    return UART_ERR_INVALID_ARG;
  }
  memset(&u->diag, 0, sizeof(u->diag));
  return UART_OK;
}
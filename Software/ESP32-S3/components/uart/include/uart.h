/**
 * @file uart.h
 */
#ifndef UART_H
#define UART_H

#include "uart_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

#define UART_STORAGE_SIZE 512

typedef struct {
  uint8_t _opaque[UART_STORAGE_SIZE];
} __attribute__((aligned(4))) uart_storage_handle_t;

typedef struct uart_s *uart_t;

typedef enum {
  UART_OK = 0,                 /*!< Success */
  UART_ERR_INVALID_ARG = -1,   /*!< Invalid argument */
  UART_ERR_NO_MEM = -2,        /*!< Out of memory */
  UART_ERR_NOT_SUPPORTED = -3, /*!< Not supported */
  UART_ERR_TIMEOUT = -4,       /*!< Timeout, not a fatal error */
  UART_ERR_FAIL = -5,          /*!< Generic failure */
} uart_err_t;

typedef struct {
  uart_port_t port; /*!< UART port, e.g. UART_NUM_1. UART_NUM_0 is for logging*/
  uint32_t baud_rate;              /*!< e.g. 115200 */
  uart_word_length_t data_bits;    /*!< e.g. UART_DATA_8_BITS */
  uart_parity_t parity;            /*!< e.g. UART_PARITY_DISABLE */
  uart_stop_bits_t stop_bits;      /*!< e.g. UART_STOP_BITS_1 */
  uart_hw_flowcontrol_t flow_ctrl; /*!< e.g. UART_HW_FLOWCTRL_DISABLE */
  int tx_gpio;                     /*!< TX pin, -1 = not used */
  int rx_gpio;                     /*!< RX pin, -1 = not used */
  int rts_gpio;                    /*!< RTS pin, -1 = not used */
  int cts_gpio;                    /*!< CTS pin, -1 = not used */
  size_t rx_buf_size; /*!< RX ring buffer, must be > UART_HW_FIFO_LEN (128) */
  size_t tx_buf_size; /*!< TX ring buffer, 0 or > UART_HW_FIFO_LEN (128) */
} uart_cfg_t;

typedef struct {
  uint32_t tx_bytes;    /*!< Total bytes written */
  uint32_t rx_bytes;    /*!< Total bytes read */
  uint32_t tx_err_cnt;  /*!< TX errors */
  uint32_t rx_err_cnt;  /*!< RX errors, framing / parity / overrun */
  uint32_t timeout_cnt; /*!< Read timeouts, normal when task polls */
} uart_diag_t;

/**
 * @brief Initialize UART and install the driver.
 * @note After successful init the port is ready for uart_write/uart_read.
 */
uart_err_t uart_init(uart_storage_handle_t *storage, const uart_cfg_t *cfg,
                     uart_t *out);

/**
 * @brief Uninstall the driver, detach pins, and zero the handle storage.
 * @note Storage can be reused after a subsequent uart_init.
 */
uart_err_t uart_destroy(uart_t u);

uart_err_t uart_flush_rx_buf(uart_t u);

/**
 * @brief Wait until all queued TX bytes have been transmitted.
 * @param timeout_ms UINT32_MAX blocks indefinitely.
 */
uart_err_t uart_wait_tx_complete(uart_t u, uint32_t timeout_ms);

/**
 * @brief Write bytes to UART.
 * @param written Receives number of bytes queued; may be < len on error.
 * @param timeout_ms Timeout for uart_wait_tx_done phase; UINT32_MAX = block.
 * @retval UART_OK        all bytes queued and flushed to wire.
 * @retval UART_ERR_TIMEOUT driver did not drain in time (bytes may still be in
 * flight).
 */
uart_err_t uart_write(uart_t u, const uint8_t *data, size_t len,
                      size_t *written, uint32_t timeout_ms);

/**
 * @brief Get number of bytes currently waiting in the RX ring buffer.
 */
uart_err_t uart_get_rx_buffered(uart_t u, size_t *out_len);

/**
 * @brief Read bytes from UART.
 * @note Partial reads are normal: UART_OK may return *read < cap when the
 *       driver received fewer bytes than requested before the timeout elapsed
 *       with at least one byte available. UART_ERR_TIMEOUT means no bytes
 *       arrived within timeout_ms.
 * @param timeout_ms UINT32_MAX blocks until at least one byte is available.
 */
uart_err_t uart_read(uart_t u, uint8_t *out, size_t cap, size_t *read,
                     uint32_t timeout_ms);

uart_err_t uart_reconfig_baudrate(uart_t u, uint32_t new_rate);

uart_err_t uart_get_diag(uart_t u, uart_diag_t *out);

uart_err_t uart_reset_diag(uart_t u);

#ifdef __cplusplus
}
#endif

#endif /* UART_H */
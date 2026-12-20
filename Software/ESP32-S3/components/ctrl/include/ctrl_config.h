/**
 * @file ctrl_config.h
 */
#ifndef CTRL_CONFIG_H
#define CTRL_CONFIG_H

#if defined(ESP_PLATFORM)
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#define CTRL_UART_LOG_TAG "ctrl_uart"
#define CTRL_LOGE(fmt, ...) ESP_LOGE(CTRL_UART_LOG_TAG, fmt, ##__VA_ARGS__)
#define CTRL_LOGW(fmt, ...) ESP_LOGW(CTRL_UART_LOG_TAG, fmt, ##__VA_ARGS__)
#define CTRL_LOGI(fmt, ...) ESP_LOGI(CTRL_UART_LOG_TAG, fmt, ##__VA_ARGS__)
#endif

#define CTRL_UART_TASK_STACK 4096
#define CTRL_UART_TASK_PRIO 5
#define CTRL_UART_TASK_CORE 0

#define CTRL_UART_RX_LINE_MAX 512
#define CTRL_UART_TX_RESP_MAX 128

#define CTRL_UART_READ_TIMEOUT_MS 150
#define CTRL_UART_TX_TIMEOUT_MS 200
#define CTRL_UART_CMD_TIMEOUT_MS 50
#define CTRL_UART_STOP_TIMEOUT_MS 500

#endif /* CTRL_CONFIG_H */
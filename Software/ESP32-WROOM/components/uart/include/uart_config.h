/**
 * @uart_config.h
 */
#ifndef UART_CONFIG_H
#define UART_CONFIG_H

#if defined(ESP_PLATFORM)
#include <esp_log.h>

#include <driver/gpio.h>
#include <driver/uart.h>
#include <portmacro.h>
#include <soc/soc_caps.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define UART_LOG_TAG "uart"
#define UART_LOGE(fmt, ...) ESP_LOGE(UART_LOG_TAG, fmt, ##__VA_ARGS__)
#define UART_LOGW(fmt, ...) ESP_LOGW(UART_LOG_TAG, fmt, ##__VA_ARGS__)
#define UART_LOGI(fmt, ...) ESP_LOGI(UART_LOG_TAG, fmt, ##__VA_ARGS__)
#define UART_LOGD(fmt, ...) ESP_LOGD(UART_LOG_TAG, fmt, ##__VA_ARGS__)
#endif

#define UART_DEFAULT_BAUDRATE 9600
#define UART_DEFAULT_RX_BUF_SIZE 1024
#define UART_DEFAULT_TX_BUF_SIZE 1024

#endif /* UART_CONFIG_H*/
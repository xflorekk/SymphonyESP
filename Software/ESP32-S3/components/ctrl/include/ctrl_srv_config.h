/*
 * @file ctrl_srv_config.h
 */

#ifndef CTRL_SRV_CONFIG_H
#define CTRL_SRV_CONFIG_H

#define CTRL_SRV_DEFAULT_PORT 9001
#define CTRL_SRV_MAX_CLIENTS 4
#define CTRL_SRV_RX_BUF_SIZE 1024
#define CTRL_SRV_IDLE_TIMEOUT_MS 3000000U

#define CTRL_SRV_TASK_STACK 8192
#define CTRL_SRV_TASK_PRIO 4
#define CTRL_SRV_TASK_CORE 0

#if defined(ESP_PLATFORM)

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#define CTRL_SRV_LOG_TAG "ctrl_srv"
#define CTRL_SRV_LOGE(fmt, ...) ESP_LOGE(CTRL_SRV_LOG_TAG, fmt, ##__VA_ARGS__)
#define CTRL_SRV_LOGW(fmt, ...) ESP_LOGW(CTRL_SRV_LOG_TAG, fmt, ##__VA_ARGS__)
#define CTRL_SRV_LOGI(fmt, ...) ESP_LOGI(CTRL_SRV_LOG_TAG, fmt, ##__VA_ARGS__)
#define CTRL_SRV_LOGD(fmt, ...) ESP_LOGD(CTRL_SRV_LOG_TAG, fmt, ##__VA_ARGS__)

#endif

#endif
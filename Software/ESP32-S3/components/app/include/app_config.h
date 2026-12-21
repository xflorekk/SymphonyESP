/**
 * @file app_config.h
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#if defined(ESP_PLATFORM)

/* FreeRTOS */
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

/* ESP-IDF */
#include <esp_heap_caps.h>
#include <esp_log.h>

#define APP_DEBUG_LOGI 1
#if APP_DEBUG_LOGI
#define APP_LOG_TAG "app"
#define APP_LOGE(fmt, ...) ESP_LOGE(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#define APP_LOGW(fmt, ...) ESP_LOGW(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#define APP_LOGI(fmt, ...) ESP_LOGI(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#define APP_LOGD(fmt, ...) ESP_LOGD(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#else
#define APP_LOG_TAG "app"
#define APP_LOGE(fmt, ...)                                                     \
  do {                                                                         \
  } while (0)
#define APP_LOGW(fmt, ...)                                                     \
  do {                                                                         \
  } while (0)
#define APP_LOGI(fmt, ...)                                                     \
  do {                                                                         \
  } while (0)
#define APP_LOGD(fmt, ...)                                                     \
  do {                                                                         \
  } while (0)
#endif

#else /* !ESP_PLATFORM */

#include <stdio.h>

#define APP_LOG_TAG "app"
#define APP_LOGE(fmt, ...)                                                     \
  fprintf(stderr, "[E][%s] " fmt "\n", APP_LOG_TAG, ##__VA_ARGS__)
#define APP_LOGW(fmt, ...)                                                     \
  fprintf(stderr, "[W][%s] " fmt "\n", APP_LOG_TAG, ##__VA_ARGS__)
#define APP_LOGI(fmt, ...)                                                     \
  fprintf(stderr, "[I][%s] " fmt "\n", APP_LOG_TAG, ##__VA_ARGS__)
#define APP_LOGD(fmt, ...)                                                     \
  do {                                                                         \
  } while (0)

#endif /* ESP_PLATFORM */

/* APP components values */
#define APP_STORAGE_SIZE (24 * 1024U)
#define APP_TX_BUF_SIZE 2048U

/* Task config */
#ifndef APP_TASK_CORE
#define APP_TASK_CORE 0
#endif
#ifndef APP_TASK_PRIO
#define APP_TASK_PRIO 5
#endif
#ifndef APP_TASK_STACK
#define APP_TASK_STACK 8192U
#endif

/* Queues */
#ifndef APP_CMD_QUEUE_LEN
#define APP_CMD_QUEUE_LEN 8U
#endif
#ifndef APP_EVT_QUEUE_LEN
#define APP_EVT_QUEUE_LEN 16U
#endif

/* Timeouts */
#ifndef APP_DEFAULT_CMD_TIMEOUT_MS
#define APP_DEFAULT_CMD_TIMEOUT_MS 1000U
#endif

#endif /* APP_CONFIG_H */
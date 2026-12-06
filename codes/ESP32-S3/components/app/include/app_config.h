#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* ---- Detekcja platformy ---- */
#if defined(ESP_PLATFORM)
#define APP_PLATFORM_ESP 1
#else
#define APP_PLATFORM_ESP 0
#endif

/* ---- FreeRTOS ---- */
#if APP_PLATFORM_ESP
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

/* ---- Logi ---- */
#if APP_PLATFORM_ESP
#include <esp_heap_caps.h>
#include <esp_log.h>

#define APP_LOG_TAG "app"
#define APP_LOGE(fmt, ...) ESP_LOGE(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#define APP_LOGW(fmt, ...) ESP_LOGW(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#define APP_LOGI(fmt, ...) ESP_LOGI(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#define APP_LOGD(fmt, ...) ESP_LOGD(APP_LOG_TAG, fmt, ##__VA_ARGS__)
#else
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
#endif

/* ---- Task defaults ---- */
#ifndef APP_TASK_CORE
#define APP_TASK_CORE 0
#endif
#ifndef APP_TASK_PRIO
#define APP_TASK_PRIO 5
#endif
#ifndef APP_TASK_STACK
#define APP_TASK_STACK 8192U
#endif

/* ---- Kolejki ---- */
#ifndef APP_CMD_QUEUE_LEN
#define APP_CMD_QUEUE_LEN 8U
#endif
#ifndef APP_EVT_QUEUE_LEN
#define APP_EVT_QUEUE_LEN 16U
#endif

/* ---- Timeouty ---- */
#ifndef APP_DEFAULT_CMD_TIMEOUT_MS
#define APP_DEFAULT_CMD_TIMEOUT_MS 1000U
#endif

/* ---- SAFE state ---- */
#ifndef APP_SAFE_ENTER_ERR_THRESHOLD
#define APP_SAFE_ENTER_ERR_THRESHOLD 3U
#endif
#ifndef APP_SAFE_ENTER_WINDOW_MS
#define APP_SAFE_ENTER_WINDOW_MS 5000U
#endif

#endif /* APP_CONFIG_H */
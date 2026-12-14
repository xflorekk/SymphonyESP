/**
 * @file pipe_config.h
 */

#ifndef PIPE_CONFIG_H
#define PIPE_CONFIG_H

/* ====================================================================
 * 1. Detekcja platformy
 * ==================================================================== */
#if defined(ESP_PLATFORM)
#define PIPE_PLATFORM_ESP 1
#else
#define PIPE_PLATFORM_ESP 0
#endif

#ifndef PIPE_USE_FREERTOS
#define PIPE_USE_FREERTOS PIPE_PLATFORM_ESP
#endif

/* ====================================================================
 * 2. Nagłówki FreeRTOS
 * ==================================================================== */
#if PIPE_USE_FREERTOS
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

/* ====================================================================
 * 3. Logowanie platformowe
 * ==================================================================== */
#if PIPE_PLATFORM_ESP
#include <esp_log.h>

#define PIPE_LOG_TAG "pipe"
#define PIPE_LOGE(fmt, ...) ESP_LOGE(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)
#define PIPE_LOGW(fmt, ...) ESP_LOGW(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)
#define PIPE_LOGI(fmt, ...) ESP_LOGI(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)
#define PIPE_LOGD(fmt, ...) ESP_LOGD(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)

#else /* !PIPE_PLATFORM_ESP */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIPE_LOG_TAG "pipe"
#define PIPE_LOGE(fmt, ...)                                                    \
  fprintf(stderr, "[E][%s] " fmt "\n", PIPE_LOG_TAG, ##__VA_ARGS__)
#define PIPE_LOGW(fmt, ...)                                                    \
  fprintf(stderr, "[W][%s] " fmt "\n", PIPE_LOG_TAG, ##__VA_ARGS__)
#define PIPE_LOGI(fmt, ...)                                                    \
  fprintf(stderr, "[I][%s] " fmt "\n", PIPE_LOG_TAG, ##__VA_ARGS__)
#define PIPE_LOGD(fmt, ...)                                                    \
  do {                                                                         \
  } while (0)
#endif /* PIPE_PLATFORM_ESP */

#ifndef PIPE_TASK_CORE
#define PIPE_TASK_CORE 0
#endif
#ifndef PIPE_TASK_PRIO
#define PIPE_TASK_PRIO 6
#endif
#ifndef PIPE_TASK_STACK
#define PIPE_TASK_STACK 8192U
#endif

#ifndef PIPE_CMD_QUEUE_LEN
#define PIPE_CMD_QUEUE_LEN 8U
#endif

#ifndef PIPE_API_CMD_TIMEOUT_MS
#define PIPE_API_CMD_TIMEOUT_MS 5000U
#endif

#endif /* PIPE_CONFIG_H */
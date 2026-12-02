/**
 * @file pipeline_config.h
 * @brief Konfiguracja kompilacji i parametry domyślne komponentu pipeline.
 */

#ifndef PIPELINE_CONFIG_H
#define PIPELINE_CONFIG_H

/* ====================================================================
 * 1. Detekcja platformy
 * ==================================================================== */
#if defined(ESP_PLATFORM)
#define PIPELINE_PLATFORM_ESP 1
#else
#define PIPELINE_PLATFORM_ESP 0
#endif

#ifndef PIPELINE_USE_FREERTOS
#define PIPELINE_USE_FREERTOS PIPELINE_PLATFORM_ESP
#endif

/* ====================================================================
 * 2. Nagłówki FreeRTOS
 * ==================================================================== */
#if PIPELINE_USE_FREERTOS
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

/* ====================================================================
 * 3. Logowanie platformowe
 * ==================================================================== */
#if PIPELINE_PLATFORM_ESP
#include <esp_log.h>

#define PIPE_LOG_TAG "pipe"
#define PIPE_LOGE(fmt, ...) ESP_LOGE(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)
#define PIPE_LOGW(fmt, ...) ESP_LOGW(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)
#define PIPE_LOGI(fmt, ...) ESP_LOGI(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)
#define PIPE_LOGD(fmt, ...) ESP_LOGD(PIPE_LOG_TAG, fmt, ##__VA_ARGS__)

#else /* !PIPELINE_PLATFORM_ESP */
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
#endif /* PIPELINE_PLATFORM_ESP */

/* ====================================================================
 * 4. Parametry tasków FreeRTOS (przypisanie do rdzeni ESP32-S3)
 * ==================================================================== */
#ifndef PIPE_CTRL_TASK_CORE
#define PIPE_CTRL_TASK_CORE 0
#endif
#ifndef PIPE_CTRL_TASK_PRIO
#define PIPE_CTRL_TASK_PRIO 5
#endif
#ifndef PIPE_CTRL_TASK_STACK
#define PIPE_CTRL_TASK_STACK 4096U
#endif

#ifndef PIPE_IN_TASK_CORE
#define PIPE_IN_TASK_CORE 0
#endif
#ifndef PIPE_IN_TASK_PRIO
#define PIPE_IN_TASK_PRIO 4
#endif
#ifndef PIPE_IN_TASK_STACK
#define PIPE_IN_TASK_STACK 4096U
#endif

#ifndef PIPE_DEC_TASK_CORE
#define PIPE_DEC_TASK_CORE 1
#endif
#ifndef PIPE_DEC_TASK_PRIO
#define PIPE_DEC_TASK_PRIO 5
#endif
#ifndef PIPE_DEC_TASK_STACK
#define PIPE_DEC_TASK_STACK 16384U /* Wymagane przez dekoder FLAC */
#endif

#ifndef PIPE_OUT_TASK_CORE
#define PIPE_OUT_TASK_CORE 1
#endif
#ifndef PIPE_OUT_TASK_PRIO
#define PIPE_OUT_TASK_PRIO 6 /* Najwyższy priorytet — tempo DMA I2S */
#endif
#ifndef PIPE_OUT_TASK_STACK
#define PIPE_OUT_TASK_STACK 4096U
#endif

/* ====================================================================
 * 5. Domyślne rozmiary buforów, ramek i kolejek
 * ==================================================================== */
#ifndef PIPE_DEFAULT_CMP_BUF_BYTES
#define PIPE_DEFAULT_CMP_BUF_BYTES (256U * 1024U)
#endif

#ifndef PIPE_DEFAULT_PCM_BUF_BYTES
#define PIPE_DEFAULT_PCM_BUF_BYTES (256U * 1024U)
#endif

#ifndef PIPE_DEFAULT_PREBUF_BYTES
#define PIPE_DEFAULT_PREBUF_BYTES (32U * 1024U)
#endif

/* Maksymalny rozmiar jednej ramki PCM po konwersji do 32-bit
 * (FLAC 24-bit / 96 kHz stereo: 8192 próbek * 2 ch * 4 B = 65 536 B) */
#ifndef PIPE_MAX_PCM_FRAME_BYTES
#define PIPE_MAX_PCM_FRAME_BYTES 65536U
#endif

/* Bufor pomocniczy w PSRAM do sklejania pojedynczej ramki skompresowanej
 * rozciętej na fizycznej granicy pierścienia buf_cmp */
#ifndef PIPE_SEAM_BUF_BYTES
#define PIPE_SEAM_BUF_BYTES (32U * 1024U)
#endif

/* Rozmiar pojedynczego żądania odczytu ze źródła (TCP / Radio / I2S DIN) */
#ifndef PIPE_IN_CHUNK_BYTES
#define PIPE_IN_CHUNK_BYTES 4096U
#endif

#ifndef PIPE_CMD_QUEUE_LEN
#define PIPE_CMD_QUEUE_LEN 8U
#endif

#ifndef PIPE_WAIT_TIMEOUT_MS
#define PIPE_WAIT_TIMEOUT_MS 10U
#endif

/* Domyślna konfiguracja DMA i zegara dla wyjścia I2S TX */
#ifndef PIPE_DEFAULT_I2S_PORT
#define PIPE_DEFAULT_I2S_PORT I2S_NUM_0
#endif

#ifndef PIPE_DEFAULT_I2S_RATE
#define PIPE_DEFAULT_I2S_RATE 44100U
#endif

#ifndef PIPE_DEFAULT_DMA_BUF_COUNT
#define PIPE_DEFAULT_DMA_BUF_COUNT 8U
#endif

#ifndef PIPE_DEFAULT_DMA_BUF_LEN
#define PIPE_DEFAULT_DMA_BUF_LEN 256U
#endif

#endif /* PIPELINE_CONFIG_H */
/**
 * @file asrc_config.h
 * @brief Konfiguracja i wartości domyślne komponentu ASRC (Audio Sources).
 */

#ifndef ASRC_CONFIG_H
#define ASRC_CONFIG_H

/* ====================================================================
 * 1. Detekcja platformy
 * ==================================================================== */
#if defined(ESP_PLATFORM)
#define ASRC_PLATFORM_ESP 1
#else
#define ASRC_PLATFORM_ESP 0
#endif

#ifndef ASRC_USE_FREERTOS
#define ASRC_USE_FREERTOS ASRC_PLATFORM_ESP
#endif

/* ====================================================================
 * 2. Nagłówki FreeRTOS
 * ==================================================================== */
#if ASRC_USE_FREERTOS
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

/* ====================================================================
 * 3. Logowanie platformowe
 * ==================================================================== */
#if ASRC_PLATFORM_ESP
#include <esp_log.h>

#define ASRC_LOG_TAG "asrc"
#define ASRC_LOGE(fmt, ...) ESP_LOGE(ASRC_LOG_TAG, fmt, ##__VA_ARGS__)
#define ASRC_LOGW(fmt, ...) ESP_LOGW(ASRC_LOG_TAG, fmt, ##__VA_ARGS__)
#define ASRC_LOGI(fmt, ...) ESP_LOGI(ASRC_LOG_TAG, fmt, ##__VA_ARGS__)
#define ASRC_LOGD(fmt, ...) ESP_LOGD(ASRC_LOG_TAG, fmt, ##__VA_ARGS__)

#else /* !ASRC_PLATFORM_ESP */
#include <stdio.h>

#define ASRC_LOG_TAG "asrc"
#define ASRC_LOGE(fmt, ...)                                                    \
  fprintf(stderr, "[E][%s] " fmt "\n", ASRC_LOG_TAG, ##__VA_ARGS__)
#define ASRC_LOGW(fmt, ...)                                                    \
  fprintf(stderr, "[W][%s] " fmt "\n", ASRC_LOG_TAG, ##__VA_ARGS__)
#define ASRC_LOGI(fmt, ...)                                                    \
  fprintf(stderr, "[I][%s] " fmt "\n", ASRC_LOG_TAG, ##__VA_ARGS__)
#define ASRC_LOGD(fmt, ...)                                                    \
  do {                                                                         \
  } while (0)
#endif /* ASRC_PLATFORM_ESP */

/* ====================================================================
 * 4. Parametry domyślne źródła TCP (PULL GCHK/DCHK)
 * ==================================================================== */
#ifndef ASRC_TCP_MAX_HOST_LEN
#define ASRC_TCP_MAX_HOST_LEN 64U
#endif

#ifndef ASRC_TCP_DEFAULT_CHUNK_BYTES
#define ASRC_TCP_DEFAULT_CHUNK_BYTES (16U * 1024U)
#endif

#ifndef ASRC_TCP_MIN_CHUNK_BYTES
#define ASRC_TCP_MIN_CHUNK_BYTES 1024U
#endif

#ifndef ASRC_TCP_MAX_CHUNK_BYTES
#define ASRC_TCP_MAX_CHUNK_BYTES (64U * 1024U)
#endif

#ifndef ASRC_TCP_DEFAULT_CONN_TMO_MS
#define ASRC_TCP_DEFAULT_CONN_TMO_MS 2500U
#endif

#ifndef ASRC_TCP_DEFAULT_RESP_TMO_MS
#define ASRC_TCP_DEFAULT_RESP_TMO_MS 4000U
#endif

#ifndef ASRC_TCP_DEFAULT_POLL_MS
#define ASRC_TCP_DEFAULT_POLL_MS 50U
#endif

/* ====================================================================
 * 5. Parametry domyślne źródła HTTP / ICY (radio internetowe)
 * ==================================================================== */
#ifndef ASRC_RADIO_MAX_URL_LEN
#define ASRC_RADIO_MAX_URL_LEN 256U
#endif

#ifndef ASRC_RADIO_MAX_HOST_LEN
#define ASRC_RADIO_MAX_HOST_LEN 128U
#endif

#ifndef ASRC_RADIO_MAX_PATH_LEN
#define ASRC_RADIO_MAX_PATH_LEN 256U
#endif

#ifndef ASRC_RADIO_META_MAX_LEN
#define ASRC_RADIO_META_MAX_LEN 64U
#endif

#ifndef ASRC_RADIO_DEFAULT_MAX_REDIRECTS
#define ASRC_RADIO_DEFAULT_MAX_REDIRECTS 5U
#endif

#ifndef ASRC_RADIO_DEFAULT_CONN_TMO_MS
#define ASRC_RADIO_DEFAULT_CONN_TMO_MS 10000U
#endif

#ifndef ASRC_RADIO_DEFAULT_READ_TMO_MS
#define ASRC_RADIO_DEFAULT_READ_TMO_MS 10000U
#endif

#ifndef ASRC_RADIO_DEFAULT_POLL_MS
#define ASRC_RADIO_DEFAULT_POLL_MS 50U
#endif

#ifndef ASRC_RADIO_SO_RCVBUF_BYTES
#define ASRC_RADIO_SO_RCVBUF_BYTES (64U * 1024U)
#endif

#endif /* ASRC_CONFIG_H */
/**
 * abuf_config.h - abuf's compilation configuration
 */
#ifndef ABUF_CONFIG_H
#define ABUF_CONFIG_H

/**
 * 1. Platform auto-detection
 */
#if defined(ESP_PLATFORM)
#define ABUF_PLATFORM_ESP 1
#else
#define ABUF_PLATFORM_ESP 0
#endif

/**
 * 2. Feature flags - overridable defaults
 */
#ifndef ABUF_USE_FREERTOS
#define ABUF_USE_FREERTOS ABUF_PLATFORM_ESP
#endif

/**
 * Default copy variants abuf_write/abuf_read
 * Non zero-copy, convenient
 */
#ifndef ABUF_MEMCPY_VARIANT
#define ABUF_MEMCPY_VARIANT 1
#endif

/**
 */
#ifndef ABUF_STRICT_FRAME
#define ABUF_STRICT_FRAME 1
#endif

/**
 * 3. FreeRTOS headers - gate on ABUF_USE_FREERTOS
 */
#if ABUF_USE_FREERTOS
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

/**
 * 4. Platform-specific: ESP-IDF vs host
 *
 * Logging, heap caps, attr - these are ESP-IDF specifics, NOT FreeRTOS.
 * On non-ESP (host, FreeRTOS Posix simulator) we fall back to libc
 */
#if ABUF_PLATFORM_ESP
#include <esp_attr.h>  /* EXT_RAM_BSS_ATTR */
#include <esp_cache.h> /* esp_cache_msync, ESP_CACHE_MSYNC_FLAG */
#include <esp_heap_caps.h>
#include <esp_log.h>

/**
 * ESP32-S3 współdzieli L1 Data Cache między CPU0 i CPU1, więc transfery
 * CPU <-> CPU przez PSRAM są spójne bez esp_cache_msync() (a unieważnianie
 * linii 64 B przy frame_size < 64 B niszczy niezatwierdzone zapisy sąsiednich
 * ramek). Włącz 1 tylko wtedy, gdy do bufora w PSRAM pisze/czyta bezpośrednio
 * kontroler DMA (wymaga wtedy frame_size będącego wielokrotnością 64 B).
 */
#ifndef ABUF_USE_CACHE_MSYNC
#define ABUF_USE_CACHE_MSYNC 0
#endif

#define ABUF_LOG_TAG "abuf"
#define ABUF_LOGE(fmt, ...) ESP_LOGE(ABUF_LOG_TAG, fmt, ##__VA_ARGS__)
#define ABUF_LOGW(fmt, ...) ESP_LOGW(ABUF_LOG_TAG, fmt, ##__VA_ARGS__)
#define ABUF_LOGI(fmt, ...) ESP_LOGI(ABUF_LOG_TAG, fmt, ##__VA_ARGS__)
#define ABUF_LOGD(fmt, ...) ESP_LOGD(ABUF_LOG_TAG, fmt, ##__VA_ARGS__)
/* Heap allocation with memory caps; */
#define ABUF_MALLOC_CAPS(bytes, caps) heap_caps_malloc((bytes), (caps))

#else /* !ABUF_PLATFORM_ESP*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ABUF_LOG_TAG "abuf"
#define ABUF_LOGE(fmt, ...)                                                    \
  fprintf(stderr, "[E][%s] " fmt "\n", ABUF_LOG_TAG, ##__VA_ARGS__)
#define ABUF_LOGW(fmt, ...)                                                    \
  fprintf(stderr, "[W][%s] " fmt "\n", ABUF_LOG_TAG, ##__VA_ARGS__)
#define ABUF_LOGI(fmt, ...)                                                    \
  fprintf(stderr, "[I][%s] " fmt "\n", ABUF_LOG_TAG, ##__VA_ARGS__)
#define ABUF_LOGD(fmt, ...)                                                    \
  do {                                                                         \
  } while (0)

#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif

/* On host, ignore memory caps - just use malloc */
#define ABUF_MALLOC_CAPS(bytes, caps) malloc(bytes)

#endif /* ABUF_PLATFORM_ESP*/

#if ABUF_PLATFORM_ESP
#include <sdkconfig.h>
#if defined(CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE)
#define ABUF_CACHE_LINE CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE
#elif defined(CONFIG_ESP32S2_DATA_CACHE_LINE_SIZE)
#define ABUF_CACHE_LINE CONFIG_ESP32S2_DATA_CACHE_LINE_SIZE
#elif defined(CONFIG_ESP32_DATA_CACHE_LINE_SIZE)
#define ABUF_CACHE_LINE CONFIG_ESP32_DATA_CACHE_LINE_SIZE
#else
/* Fallback dla nietypowych targetów */
#define ABUF_CACHE_LINE 64
#endif
#else
#define ABUF_CACHE_LINE 64
#endif

#endif /* ABUF_CONFIG_H */

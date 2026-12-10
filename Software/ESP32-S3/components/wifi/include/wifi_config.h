/*
 * @file wifi_config.h
 *
 */

#ifndef WIFI_CONFIG_H
#define WIFI_CONFIG_H

#if defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <esp_wifi_types_generic.h>

#define WIFI_LOG_TAG "wifi"
#define WIFI_DEBUG 1
#if WIFI_DEBUG
/** @brief Wrapper for `ESP_LOGI` with built-in `TAG`. */
#define WIFI_LOGI(...) ESP_LOGI(WIFI_LOG_TAG, __VA_ARGS__)
/** @brief Wrapper for `ESP_LOGW` with built-in `TAG`. */
#define WIFI_LOGW(...) ESP_LOGW(WIFI_LOG_TAG, __VA_ARGS__)
/** @brief Wrapper for `ESP_LOGE` with built-in `TAG`. */
#define WIFI_LOGE(...) ESP_LOGE(WIFI_LOG_TAG, __VA_ARGS__)
#else
#define WIFI_LOGI(...)                                                         \
  do {                                                                         \
  } while (0)
#define WIFI_LOGW(...)                                                         \
  do {                                                                         \
  } while (0)
#define WIFI_LOGE(...)                                                         \
  do {                                                                         \
  } while (0)
#endif
#endif

#endif /* WIFI_CONFIG_H */
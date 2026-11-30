/**
 * ai2s_config.h - ai2s's compiltation configuration
 */
#ifndef AI2S_CONFIG_H
#define AI2S_CONFIG_H

/**
 * Platform auto-dectection
 */
#if defined(ESP_PLATFORM)
#define AI2S_PLATFORM_ESP 1
#else
#define AI2S_PLATFORM_ESP 0
#endif

#ifndef AI2S_USE_FREERTOS
#define AI2S_USE_FREERTOS AI2S_PLATFORM_ESP
#endif

#if AI2S_USE_FREERTOS
#include <freertos/FreeRTOS.h>
#endif

#if AI2S_PLATFORM_ESP
#include <driver/i2s_common.h>
#include <driver/i2s_std.h>
#include <esp_log.h>
#include <soc/soc_caps.h>

#define AI2S_LOG_TAG "ai2s"
#define AI2S_LOGE(fmt, ...) ESP_LOGE(AI2S_LOG_TAG, fmt, ##__VA_ARGS__)
#define AI2S_LOGW(fmt, ...) ESP_LOGW(AI2S_LOG_TAG, fmt, ##__VA_ARGS__)
#define AI2S_LOGI(fmt, ...) ESP_LOGI(AI2S_LOG_TAG, fmt, ##__VA_ARGS__)
#define AI2S_LOGD(fmt, ...) ESP_LOGD(AI2S_LOG_TAG, fmt, ##__VA_ARGS__)

#if SOC_I2S_SUPPORTS_APLL
#define AI2S_CLK_SRC I2S_CLK_SRC_APLL
#else
#define AI2S_CLK_SRC I2S_CLK_SRC_PLL_160M
#endif

#else
#include <stdio.h>
#include <string.h>
#define AI2S_LOG_TAG "ai2s"
#define AI2S_LOGE(fmt, ...)                                                    \
  fprintf(stderr, "[E][%s] " fmt "\n", AI2S_LOG_TAG, ##__VA_ARGS__)
#define AI2S_LOGW(fmt, ...)                                                    \
  fprintf(stderr, "[W][%s] " fmt "\n", AI2S_LOG_TAG, ##__VA_ARGS__)
#define AI2S_LOGI(fmt, ...)                                                    \
  fprintf(stderr, "[I][%s] " fmt "\n", AI2S_LOG_TAG, ##__VA_ARGS__)

#endif

#endif // AI2S_CONFIG_H
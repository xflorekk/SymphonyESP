/**
 * adec_config.h - adec's complitation configuration
 */
#ifndef ADEC_CONFIG_H
#define ADEC_CONFIG_H

#if defined(ESP_PLATFORM)
#define ADEC_PLATFORM_ESP 1
#else
#define ADEC_PLATFORM_ESP 0
#endif

#if ADEC_PLATFORM_ESP
#include <esp_audio_dec_default.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_log.h>

#define ADEC_LOG_TAG "adec"
#define ADEC_LOGE(fmt, ...) ESP_LOGE(ADEC_LOG_TAG, fmt, ##__VA_ARGS__)
#define ADEC_LOGW(fmt, ...) ESP_LOGW(ADEC_LOG_TAG, fmt, ##__VA_ARGS__)
#define ADEC_LOGI(fmt, ...) ESP_LOGI(ADEC_LOG_TAG, fmt, ##__VA_ARGS__)
#else
#include <stdio.h>
#include <string.h>
#define ADEC_LOG_TAG "adec"
#define ADEC_LOGE(fmt, ...)                                                    \
  fprintf(stderr, "[E][%s] " fmt "\n", ADEC_LOG_TAG, ##__VA_ARGS__)
#define ADEC_LOGW(fmt, ...)                                                    \
  fprintf(stderr, "[W][%s] " fmt "\n", ADEC_LOG_TAG, ##__VA_ARGS__)
#define ADEC_LOGI(fmt, ...)                                                    \
  fprintf(stderr, "[I][%s] " fmt "\n", ADEC_LOG_TAG, ##__VA_ARGS__)
#endif

#endif /* ADEC_CONFIG_H */
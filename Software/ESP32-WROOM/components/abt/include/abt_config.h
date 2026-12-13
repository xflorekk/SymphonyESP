/**
 * @file abt_config.h
 */
#ifndef ABT_CONFIG_H
#define ABT_CONFIG_H

#if defined(ESP_PLATFORM)

#include <esp_a2dp_api.h>
#include <esp_avrc_api.h>
#include <esp_bt.h>
#include <esp_bt_main.h>
#include <esp_gap_bt_api.h>
#include <esp_log.h>

#define ABT_LOG_TAG "abt"
#define ABT_LOGE(fmt, ...) ESP_LOGE(ABT_LOG_TAG, fmt, ##__VA_ARGS__)
#define ABT_LOGW(fmt, ...) ESP_LOGW(ABT_LOG_TAG, fmt, ##__VA_ARGS__)
#define ABT_LOGI(fmt, ...) ESP_LOGI(ABT_LOG_TAG, fmt, ##__VA_ARGS__)
#define ABT_LOGD(fmt, ...) ESP_LOGD(ABT_LOG_TAG, fmt, ##__VA_ARGS__)
#else

#endif

/* Defaults*/

#define ABT_DEVICE_NAME_MAX_LEN 64
#define ABT_METADATA_MAX_LEN 64

#define ABT_DEFAULT_AUDIO_CHANNELS 2
#define ABT_DEFAULT_AUDIO_BITS 16

#endif /* ABT_CONFIG_H */
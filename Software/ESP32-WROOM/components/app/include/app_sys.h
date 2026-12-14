/*
 * @file app_sys.h
 */
#ifndef APP_SYS_H
#define APP_SYS_H

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

#define APP_METADATA_MAX_LEN 64
#define APP_METADATA_TITLE_SET (1 << 0)
#define APP_METADATA_ARTIST_SET (1 << 1)

typedef enum {
  APP_CMD_ORIGIN_BT,
  APP_CMD_ORIGIN_UART,
} app_cmd_origin_t;

typedef enum {
  APP_CMD_PLAY,
  APP_CMD_STOP,
  APP_CMD_PAUSE,

  APP_CMD_SET_VOLUME,
  APP_CMD_SET_METADATA_TITLE,
  APP_CMD_SET_METADATA_ARTIST,
  APP_CMD_SET_AUDIO_FORMAT,

  APP_CMD_GET_VOLUME,
  APP_CMD_GET_METADATA,
  APP_CMD_GET_AUDIO_FORMAT,

  APP_CMD_CLEAR_METADATA,

  APP_CMD_BT_STOP,
  APP_CMD_BT_START,
} app_cmd_id_t;

typedef struct {
  app_cmd_id_t id;
  app_cmd_origin_t origin;
  int client_fd;
  uint32_t req_id;
  union {
    struct {
      uint32_t sample_rate;
      uint8_t channels;
      uint8_t bits;
    } format;
    struct {
      char data[APP_METADATA_MAX_LEN];
    } meta;
    uint8_t volume;
  } args;
} app_cmd_t;

typedef enum {
  APP_EVT_BT_CONNECTING = 0,
  APP_EVT_BT_CONNECTED,
  APP_EVT_BT_DISCONNECTING,
  APP_EVT_BT_DISCONNECTED,
  //
  APP_EVT_AUDIO_VOLUME_CHANGED,
  APP_EVT_AUDIO_FORMAT_CHANGED,
  APP_EVT_AUDIO_METADATA_CHANGED,
  APP_EVT_AUDIO_STATE_CHANGED,
  //
  APP_EVT_PIPELINE_STATE_CHANGED,
  APP_EVT_PIPELINE_FORMAT_CHANGED,
  APP_EVT_PIPELINE_ERROR,
} app_evt_id_t;

typedef struct {
  app_evt_id_t id;
  uint32_t timestamp_ms;
} app_evt_t;

typedef enum {
  APP_STATE_INIT = 0,
  APP_STATE_IDLE,
  APP_STATE_STOPPED,
  APP_STATE_RUNNING,
} app_state_t;

typedef struct {
  struct {
    uint8_t vol_abs;
    uint8_t vol_per;
  } audio;
  struct {
    uint32_t sample_rate;
    uint8_t channels;
    uint8_t bits;
  } format;
  struct {
    char title[APP_METADATA_MAX_LEN];
    char artist[APP_METADATA_MAX_LEN];
    uint8_t meta_mask;
  } meta;
  uint32_t uptime_ms;
} app_status_t;

#ifdef __cplusplus
}
#endif

#endif /*APP_SYS_H*/
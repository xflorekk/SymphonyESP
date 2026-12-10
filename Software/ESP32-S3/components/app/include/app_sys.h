/**
 * @file app_sys.h
 */

#ifndef APP_SYS_H
#define APP_SYS_H

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>


#define APP_HOST_MAX_LEN 64
#define APP_URL_MAX_LEN 256

typedef enum {
  APP_CMD_ORIGIN_SRV = 0,
  APP_CMD_ORIGIN_UART,
  APP_CMD_ORIGIN_INTERNAL,
} app_cmd_origin_t;

typedef enum {
  APP_CMD_PLAY_TCP_STREAM = 0,
  APP_CMD_PLAY_NET_RADIO,
  APP_CMD_PLAY_I2S_DIN,
  //
  APP_CMD_PLAY,
  APP_CMD_STOP,
  APP_CMD_PAUSE,
  APP_CMD_RESUME,
  //
  APP_CMD_SET_VOLUME,
  //
  APP_CMD_GET_STATUS,
  APP_CMD_GET_DIAG,
} app_cmd_id_t;

typedef enum {
  APP_CODEC_MP3 = 0,
  APP_CODEC_AAC = 1,
  APP_CODEC_PCM = 2,
  APP_CODEC_NONE = 3,
} app_codec_t;

typedef struct {
  app_cmd_id_t cmd_id;
  app_cmd_origin_t origin;
  int client_fd;
  uint32_t req_id;
  union {
    struct {
      char host[APP_HOST_MAX_LEN];
      uint16_t port;
      app_codec_t codec;
    } tcp_stream;
    struct {
      char url[APP_URL_MAX_LEN];
      app_codec_t codec;
    } net_radio;
    struct {
      uint8_t volume;
    } audio;
  } args;
} app_cmd_t;

typedef enum {
  APP_EVT_PIPELINE_STATE_CHANGED = 0,
  APP_EVT_PIPELINE_FORMAT_CHANGED,
  APP_EVT_PIPELINE_EOS,
  APP_EVT_PIPELINE_ERROR,
  //
  APP_EVT_WIFI_GOT_IP,
  APP_EVT_WIFI_LOST_IP,
  APP_EVT_WIFI_CONNECTED,
  APP_EVT_WIFI_DISCONNECTED,
  //
  APP_EVT_CTRL_SRV_NEW_CLIENT,
  APP_EVT_CTRL_SRV_DELETE_CLIENT,
  //
  APP_EVT_DESTROY_REQ,
  //
  APP_EVT_AUDIO_VOLUME_CHANGED,
  APP_EVT_AUDIO_SOURCE_CHANGED,
  APP_EVT_AUDIO_EOS,
  APP_EVT_AUDIO_ERROR,
  APP_EVT_AUDIO_FORMAT_CHANGED,
  APP_EVT_AUDIO_STATE_CHANGED,
} app_evt_id_t;

typedef enum {
  APP_ERR_NONE = 0,
  // error codes to be added
} app_err_code_t;

typedef enum {
  APP_STATE_INIT = 0,
  APP_STATE_IDLE,
  APP_STATE_CONNECTING,
  APP_STATE_BUFFERING,
  APP_STATE_PLAYING,
  APP_STATE_PAUSED,
  APP_STATE_ERROR,
  APP_STATE_SAFE,
} app_state_id_t;

typedef struct {
  app_evt_id_t evt_id;
  uint32_t timestamp_ms;

  union {
    struct {
      app_err_code_t code;
    } err;
    struct {
      int client_fd;
    } ctrl_srv;
    struct {
      app_state_id_t new_state;
    } pipeline;
    struct {
      uint8_t new_volume;
    } audio;
  } args;
} app_evt_t;

typedef struct {
  app_state_id_t app_state;

  /* Audio state */
  struct {
    uint8_t volume;
  } audio;

  /* Source state*/
  struct {
    bool active;
    char host[APP_HOST_MAX_LEN];
    uint16_t port;
    app_codec_t codec;
  } tcp_stream;
  struct {
    bool active;
    char url[APP_URL_MAX_LEN];
    app_codec_t codec;
  } net_radio;

  /* Audio format*/
  struct {
    uint32_t sample_rate;
    uint8_t channels;
    uint8_t bits;
  } format;

  uint32_t uptime_ms;
} app_status_t;

#ifdef __cplusplus
}
#endif

#endif /* APP_SYS_H */
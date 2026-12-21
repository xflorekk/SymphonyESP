/**
 * @file app_types.h
 * @brief Common domain types, text limits and APP layer error codes.
 */
#ifndef APP_TYPES_H
#define APP_TYPES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_HOST_MAX_LEN 64U
#define APP_URL_MAX_LEN 256U
#define APP_META_MAX_LEN 64U
#define APP_BT_ERR_MSG_LEN 24U

#define APP_META_TITLE_SET (1U << 0)
#define APP_META_ARTIST_SET (1U << 1)

typedef struct {
  uint32_t sample_rate; /*!< Hz (e.g. 44100, 48000, 96000)*/
  uint8_t channels;     /*!< 1 = mono, 2 = stereo*/
  uint8_t bits;         /*!< e.g. 16, 24, 32*/
} app_audio_fmt_t;

typedef struct {
  char title[APP_META_MAX_LEN];
  char artist[APP_META_MAX_LEN];
  uint8_t mask; /* APP_META_TITLE_SET | APP_META_ARTIST_SET */
} app_audio_meta_t;

typedef enum {
  APP_SRC_NONE = 0,
  APP_SRC_SERVER,
  APP_SRC_NET_RADIO,
  APP_SRC_BT,
} app_audio_src_t;

typedef enum {
  APP_CODEC_NONE = 0,
  APP_CODEC_MP3,
  APP_CODEC_AAC,
  APP_CODEC_PCM,
} app_codec_t;

typedef enum {
  APP_PLAY_IDLE = 0,
  APP_PLAY_BUFFERING,
  APP_PLAY_RUNNING,
  APP_PLAY_PAUSED,
  APP_PLAY_ERROR,
} app_play_state_t;

typedef enum {
  APP_BT_DISCONNECTED = 0,
  APP_BT_CONNECTING,
  APP_BT_CONNECTED,
  APP_BT_DISCONNECTING,
} app_bt_conn_state_t;

typedef enum {
  APP_BT_PLAY_IDLE = 0,
  APP_BT_PLAY_BUFFERING,
  APP_BT_PLAY_RUNNING,
  APP_BT_PLAY_PAUSED,
  APP_BT_PLAY_ERROR,
} app_bt_play_state_t;

typedef enum {
  APP_ERR_OK = 0,

  /* 1xx: Syntax and contract errors (app_proto / ctrl)*/
  APP_ERR_SYNTAX = 101,
  APP_ERR_UNKNOWN_CMD = 102,
  APP_ERR_MISSING_FIELD = 103,
  APP_ERR_RANGE = 104,
  APP_ERR_BUF_TOO_SMALL = 105,

  /* 2xx: State errors and mediator's resources (app.c)*/
  APP_ERR_BUSY = 201,
  APP_ERR_INVALID_STATE = 202,
  APP_ERR_NOT_SUPPORTED = 203,
  APP_ERR_UNAVAILABLE = 204,

  /* 3xx: Subsystem errors (pipe / ctrl / bt / wifi)*/
  APP_ERR_PIPE_FAIL = 301,
  APP_ERR_UART_TX = 302,
  APP_ERR_BT_ERR = 303,
  APP_ERR_BT_TIMEOUT = 304,
} app_err_code_t;

#ifdef __cplusplus
}
#endif

#endif /* APP_TYPES_H */
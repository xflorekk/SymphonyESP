/**
 * app_cmd.h
 */

#ifndef APP_CMD_H
#define APP_CMD_H

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "pipeline.h"
#include <stddef.h>
#include <stdint.h>

/* ---- Limity pól (jedno miejsce, wszędzie reużywane) ---- */
#define APP_HOST_MAX_LEN 64
#define APP_URL_MAX_LEN 256
#define APP_SSID_MAX_LEN 32
#define APP_PASS_MAX_LEN 64

typedef enum {
  APP_ORIGIN_SRV = 0,
  APP_ORIGIN_UART,
  APP_ORIGIN_INTERNAL,
} app_origin_t;

typedef enum {
  APP_STATE_INIT = 0,
  APP_STATE_IDLE,
  APP_STATE_CONNECTING,
  APP_STATE_BUFFERING,
  APP_STATE_PLAYING,
  APP_STATE_PAUSED,
  APP_STATE_ERROR,
  APP_STATE_SAFE,
} app_state_t;

/**
 * @brief List of commands
 *
 * @note Used by app.h/.c app_proto.h/.c
 */
typedef enum {
  APP_CMD_PLAY_TCPSTREAM,
  APP_CMD_PLAY_NETRADIO,
  APP_CMD_PLAY_I2SRX,
  //
  APP_CMD_PLAY,   /*!< Play last source */
  APP_CMD_STOP,   /*!< Stop playing source, flush buffers */
  APP_CMD_PAUSE,  /*!< Stop playing source - pause*/
  APP_CMD_RESUME, /*!< Resume playing last source */
  //
  APP_CMD_SET_VOLUME,
  //
  APP_CMD_GET_STATUS,
  APP_CMD_GET_DIAG,
} app_cmd_id_t;

typedef struct {
  app_cmd_id_t id;
  app_origin_t origin;
  int client_fd;
  uint32_t req_id;
  union {
    struct {
      char host[APP_HOST_MAX_LEN];
      uint16_t port;
      adec_codec_t codec;
    } tcp;
    struct {
      char url[APP_URL_MAX_LEN];
      adec_codec_t codec; // info o codecu daje kto? wyciągamy z icy?
    } radio;
    struct {
      ai2s_audio_cfg_t cfg;
    } i2srx;
    struct {
      uint8_t percent;
    } volume;
    struct {
      char ssid[APP_SSID_MAX_LEN];
      char pass[APP_PASS_MAX_LEN];
    } wifi;
  } args;
} app_cmd_t;

typedef enum {
  APP_EVT_PIPE_STATE_CHANGED = 0,
  APP_EVT_PIPE_FORMAT_CHANGED,
  APP_EVT_PIPE_EOS,
  APP_EVT_PIPE_ERROR,
  APP_EVT_WIFI_STATUS,
  APP_EVT_SAFE_ENTERED,
} app_evt_id_t;

typedef struct {
  app_evt_id_t id;
  uint32_t ts_ms;
  union {
    pipeline_event_t pipe;
    struct {
      bool connected;
    } wifi;
    struct {
      pipeline_err_t reason;
    } safe;
  } data;
} app_evt_t;

/**
 * @brief Snapshot telemetrii (odpowiedź na GET_DIAG)
 */
typedef struct {
  app_state_t app_state;
  uint32_t uptime_ms;
  pipeline_diag_t pipeline_diag;
} app_data_t;

#ifdef __cplusplus
}
#endif

#endif

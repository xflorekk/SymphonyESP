/**
 * @file abt.h
 */
#ifndef ABT_H
#define ABT_H

#include "abt_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#define ABT_STORAGE_SIZE 4096

typedef struct {
  uint8_t _opaque[ABT_STORAGE_SIZE];
} __attribute__((aligned(8))) abt_handle_storage_t;

typedef struct abt_s *abt_t;

typedef enum {
  ABT_OK = 0,
  ABT_ERR_INVALID_ARG = -1,
  ABT_ERR_FAIL = -4,
} abt_err_t;

typedef enum {
  ABT_GAP_STATE_GENERAL_DISCOVERABLE = 0,
  ABT_GAP_STATE_NON_DISCOVERABLE,
} abt_gap_state_t;

typedef enum {
  ABT_A2DP_STATE_DISCONNECTED = 0,
  ABT_A2DP_STATE_DISCONNECTING = 1,
  ABT_A2DP_STATE_CONNECTED = 2,
  ABT_A2DP_STATE_CONNECTING = 4,
} abt_a2dp_state_t;

typedef enum {
  ABT_A2DP_AUDIO_STATE_IDLE = 0,
  ABT_A2DP_AUDIO_STATE_STREAMING = 1,
} abt_a2dp_audio_state_t;

typedef enum {
  ABT_EVENT_AUDIO_FORMAT_CHANGED = 0,
  ABT_EVENT_AUDIO_VOLUME_CHANGED,
  ABT_EVENT_AUDIO_METADATA_CHANGED,
  ABT_EVENT_AUDIO_TRACK_CHANGED,
  ABT_EVENT_AUDIO_STREAM_STARTED,
  ABT_EVENT_AUDIO_STREAM_STOPPED,
  //
  ABT_EVENT_BT_CONNECTED,
  ABT_EVENT_BT_CONNECTING,
  ABT_EVENT_BT_DISCONNECTED,
  ABT_EVENT_BT_DISCONNECTING,
} abt_event_id_t;

typedef struct {
  uint32_t sample_rate;
  uint8_t channels;
  uint8_t bits;
  uint8_t volume;
} abt_audio_t;

typedef struct {
  char artist[ABT_METADATA_MAX_LEN];
  char title[ABT_METADATA_MAX_LEN];
} abt_metadata_t;

typedef struct {
  abt_event_id_t evt_id;
  union {
    abt_audio_t audio;
    abt_metadata_t meta;
  } args;
} abt_event_t;

typedef void (*abt_on_event_cb)(void *ctx, const abt_event_t *evt);

typedef void (*abt_on_data_cb)(void *ctx, const uint8_t *data, uint32_t len);

typedef struct {
  void *event_ctx;
  void *data_ctx;
  abt_on_event_cb on_event;
  abt_on_data_cb on_data;
  char name[ABT_DEVICE_NAME_MAX_LEN];
} abt_cfg_t;

abt_err_t abt_init(abt_handle_storage_t *storage, const abt_cfg_t *cfg,
                   abt_t *out);

abt_err_t abt_destroy(abt_t bt);

abt_err_t abt_start(abt_t bt);

abt_err_t abt_stop(abt_t bt);

typedef struct {
  uint8_t diag;
} abt_diag_t;

abt_err_t abt_get_diag(abt_t bt, abt_diag_t *out);

abt_err_t abt_reset_diag(abt_t bt);

abt_err_t abt_get_metadata(abt_t bt, abt_metadata_t *out);

/* ESP32 as AVRCP Controller (CT) - API for sending commands to connected device
 * (TG)
 */
abt_err_t abt_avrc_ct_volume_cmd(abt_t bt, uint8_t vol_per);

abt_err_t abt_avrc_ct_play_cmd(abt_t bt);

abt_err_t abt_avrc_ct_pause_cmd(abt_t bt);

abt_err_t abt_avrc_ct_stop_cmd(abt_t bt);

#ifdef __cplusplus
}
#endif

#endif /* ABT_H */
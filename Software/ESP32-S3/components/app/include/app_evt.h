/**
 * @file app_evt.h
 * @brief Output contract: app_evt_id_t, app_evt_t
 */
#ifndef APP_EVT_H
#define APP_EVT_H

#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  APP_EVT_NONE = 0,

  /* System / Network (not broadcasted - not possible) */
  APP_EVT_NET_UP,
  APP_EVT_NET_DOWN,

  /* Audio / PIPE (broadcasted to PC clients)*/
  APP_EVT_AUDIO_SRC_CHANGED,
  APP_EVT_AUDIO_STATE_CHANGED,
  APP_EVT_AUDIO_FORMAT_CHANGED,
  APP_EVT_AUDIO_VOLUME_CHANGED,
  APP_EVT_AUDIO_META_CHANGED,
  APP_EVT_AUDIO_EOS,
  APP_EVT_AUDIO_ERROR,

  /* BT slave (broadcasted to PC clients)*/
  APP_EVT_BT_CONN_CHANGED,
  APP_EVT_BT_AUDIO_STATE_CHANGED,
  APP_EVT_BT_AUDIO_VOLUME_CHANGED,
  APP_EVT_BT_AUDIO_FORMAT_CHANGED,
  APP_EVT_BT_AUDIO_META_CHANGED,

  /* Internal only (never broadcasted to PC clients)*/
  APP_EVT_CTRL_CLIENT_ADD,
  APP_EVT_CTRL_CLIENT_DEL,
} app_evt_id_t;

typedef struct {
  app_evt_id_t id;

  union {
    app_audio_fmt_t audio_fmt;
    app_audio_src_t audio_src;
    app_audio_meta_t meta;
    app_play_state_t audio_state;

    struct {
      uint8_t vol_per; /*!< 0..100 */
    } audio;

    struct {
      app_err_code_t code; /*!< e.g. APP_ERR_PIPE_FAIL */
      int32_t subcode;     /*!< Original subsystem error */
    } audio_err;

    app_bt_conn_state_t bt_state;
    app_bt_play_state_t bt_audio_state;

    struct {
      uint8_t vol_per; /*!< 0..100*/
      uint8_t vol_abs; /*!< AVRCP 0..127*/
    } bt_vol;

    struct {
      int fd;
    } client;
  } args;
} app_evt_t;

#ifdef __cplusplus
}
#endif

#endif /* APP_EVT_H */
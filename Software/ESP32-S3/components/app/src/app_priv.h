/**
 * @file app_priv.h
 * @brief Private types, mediator state, pending_bt and internal proto APIs.
 */
#ifndef APP_PRIV_H
#define APP_PRIV_H

#include "app_cmd.h"
#include "app_config.h"
#include "app_evt.h"
#include "app_proto.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Shared audio format validation limits (used by app_proto_net / app_proto_bt) */
#define APP_PROTO_MAX_RATE 384000U
#define APP_PROTO_MAX_CHANNELS 8U
#define APP_PROTO_MAX_BITS 32U

/*
 * 1. Southbound commands: S3 -> WROOM (used by app.c and app_proto_bt.c)
 */

typedef enum {
  APP_BT_CMD_NONE = 0,
  APP_BT_CMD_START,       /*!< "bt_start"  - enable connectable/discoverable */
  APP_BT_CMD_STOP,        /*!< "bt_stop"   - disconnect & disable BT */
  APP_BT_CMD_AUDIO_PLAY,  /*!< "play"      - AVRCP Play */
  APP_BT_CMD_AUDIO_PAUSE, /*!< "pause"     - AVRCP Pause */
  APP_BT_CMD_AUDIO_STOP,  /*!< "stop"      - AVRCP Stop (optional) */
  APP_BT_CMD_SET_VOLUME,  /*!< "set_vol"   - push sync (id:0) to phone */
  APP_BT_CMD_SYNC, /*!< "bt_sync"   - request vol/fmt/meta/state events */
} app_bt_cmd_id_t;

typedef struct {
  app_bt_cmd_id_t id;
  uint8_t vol_per; /*!< Used for APP_BT_CMD_SET_VOLUME (0..100) */
} app_bt_cmd_t;

/*
 * 2. Mediator status snapshot (Single Source of Truth) and diagnostics
 */

typedef struct {
  bool net_up;
  app_audio_src_t active_src;
  app_play_state_t play_state;
  uint8_t master_vol; /*!< Single system volume (0..100), drives I2C */

  app_audio_fmt_t active_fmt;
  app_audio_meta_t active_meta;

  struct {
    bool configured;
    char host[APP_HOST_MAX_LEN];
    uint16_t port;
    app_codec_t codec;
  } server;

  struct {
    bool configured;
    char url[APP_URL_MAX_LEN];
    app_codec_t codec;
  } radio;

  struct {
    app_bt_conn_state_t conn_state;
    app_bt_play_state_t audio_state;
    uint8_t vol_per;
    uint8_t vol_abs;
    app_audio_fmt_t fmt;
    app_audio_meta_t meta;
  } bt;
} app_status_t;

typedef struct {
  uint32_t cmd_cnt;
  uint32_t evt_cnt;
  uint32_t err_cnt;
  _Atomic uint32_t dropped_cmd;
  _Atomic uint32_t dropped_evt;
  uint32_t bt_err_cnt;
  uint32_t uart_tx_err;
  uint32_t pipe_err_cnt;
} app_diag_t;

/*
 * 3. Private serializers (called exclusively by app.c)
 */

/* src/app_proto_net.c */
int app_proto_net_ser_ok(char *buf, size_t cap, uint32_t req_id);
int app_proto_net_ser_evt(char *buf, size_t cap, const app_evt_t *evt,
                          uint32_t ts_ms);
int app_proto_net_ser_status(char *buf, size_t cap, uint32_t req_id,
                             const app_status_t *st);
int app_proto_net_ser_diag(char *buf, size_t cap, uint32_t req_id,
                           const app_diag_t *diag, uint32_t uptime_s);

/* src/app_proto_bt.c */
int app_proto_bt_ser_cmd(char *buf, size_t cap, uint32_t req_id,
                         const app_bt_cmd_t *cmd);

#endif /* APP_PRIV_H */
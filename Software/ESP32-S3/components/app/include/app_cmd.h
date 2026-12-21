/**
 * @file app_cmd.h
 * @brief
 */
#ifndef APP_CMD_H
#define APP_CMD_H

#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  APP_CMD_ORIGIN_SRV = 0,
  APP_CMD_ORIGIN_LOCAL,
} app_cmd_origin_t;

typedef enum {
  APP_CMD_NONE = 0, /*!< guard value for zero-initialized structs*/

  /* Diagnostics and snapshots */
  APP_CMD_STATUS, /*!< return status snapshot, ACK (ok + data)*/
  APP_CMD_DIAG,   /*!< return diag snapshot, ACK (ok + data)*/

  /* Phase 1: source selection */
  APP_CMD_SET_SRC_NONE,
  APP_CMD_SET_SRC_SERVER,
  APP_CMD_SET_SRC_NET_RADIO,
  APP_CMD_SET_SRC_BT,

  /* Phase 2: source configuration (valid only for matching active_src)*/
  APP_CMD_SET_SRC_SERVER_CFG,
  APP_CMD_SET_SRC_NET_RADIO_CFG,
  APP_CMD_SET_SRC_BT_CFG,

  /* Transport and audio control (contextual to active_src)*/
  APP_CMD_STOP,
  APP_CMD_PAUSE,
  APP_CMD_RESUME,
  APP_CMD_SET_VOLUME,
  APP_CMD_SET_META, /*!< Optional track metadata (e.g. for APP_SRC_SERVER)*/
} app_cmd_id_t;

typedef struct {
  app_cmd_id_t id;
  app_cmd_origin_t origin;
  int client_fd;   /*!< TCP socket fd for APP_CMD_ORIGIN_SRV*/
  uint32_t req_id; /*!< Request correlation id from JSON ("id"), 0 if omitted*/

  union {
    struct {
      char host[APP_HOST_MAX_LEN];
      uint16_t port;
      app_codec_t codec; /*!< req. for SERVER */
    } server_cfg;
    struct {
      char url[APP_URL_MAX_LEN];
      app_codec_t codec; /*!< APP_CODEC_NONE if omitted */
    } net_radio_cfg;
    struct {
      app_audio_fmt_t fmt; /*!< 0 fields = last BT fmt or default 44100/2/16 */
    } bt_cfg;
    struct {
      uint8_t vol; /*!< 0..100 */
    } audio;
    app_audio_meta_t meta; /*!< title/artist*/
  } args;
} app_cmd_t;

#ifdef __cplusplus
}
#endif

#endif /* APP_CMD_H */
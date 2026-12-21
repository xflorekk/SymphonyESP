/**
 * @file app_proto.h
 * @brief Public parser/error-serializer API for ctrl_srv (PC) and ctrl_uart
 * (BT).
 */
#ifndef APP_PROTO_H
#define APP_PROTO_H

#include "app_cmd.h"
#include "app_evt.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 1. Northbound: PC <-> S3 (implementation in src/app_proto_net.c)
 */

/**
 * @brief Parses a single JSON command line from PC into app_cmd_t.
 *
 * Writes @p out_req_id as soon as a valid "id" field is found, even if
 * validation of later fields fails — lets ctrl_srv reply with the exact id.
 *
 * @return APP_ERR_OK on success, or APP_ERR_SYNTAX / UNKNOWN_CMD /
 *         MISSING_FIELD / RANGE / NOT_SUPPORTED.
 */
app_err_code_t app_proto_net_parse_cmd(const char *line, size_t len,
                                       app_cmd_t *out_cmd,
                                       uint32_t *out_req_id);

/**
 * @brief Serializes an error ACK frame for PC:
 *        {"id":<u32>,"status":"err","code":<int>,"msg":"<str>"[,
 * "detail":"..."]}\n
 *
 * @param detail Optional detail string (e.g. WROOM error msg); may be NULL.
 * @return Written byte count (excluding '\0'), or negative
 * -APP_ERR_BUF_TOO_SMALL.
 */
int app_proto_net_ser_err(char *buf, size_t cap, uint32_t req_id,
                          app_err_code_t code, const char *detail);

/*
 * 2. Southbound: S3 <-> WROOM (implementation in src/app_proto_bt.c)
 */
typedef enum {
  APP_PROTO_BT_RX_UNKNOWN = 0, /*!< Unrecognized frame (count as parse err) */
  APP_PROTO_BT_RX_EVT,         /*!< BT event -> out_evt populated */
  APP_PROTO_BT_RX_IGNORED,     /*!< Valid WROOM frame ignored (e.g. pipe_*) */
} app_proto_bt_rx_type_t;

/**
 * @brief Parses a single JSON line from WROOM (event or ACK/ERR response).
 *
 * ctrl_uart must NOT send any error frame back to WROOM on failure
 * (prevents UART echo loops).
 */
app_err_code_t app_proto_bt_parse_rx(const char *line, size_t len,
                                     app_proto_bt_rx_type_t *out_type,
                                     app_evt_t *out_evt);

/*
 * 3. Canonical enum <-> string helpers (single source of truth)
 */
const char *app_proto_err_to_str(app_err_code_t code);
const char *app_proto_src_to_str(app_audio_src_t src);
const char *app_proto_codec_to_str(app_codec_t codec);
const char *app_proto_play_state_to_str(app_play_state_t state);
const char *app_proto_bt_conn_to_str(app_bt_conn_state_t state);
const char *app_proto_bt_play_state_to_str(app_bt_play_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* APP_PROTO_H */
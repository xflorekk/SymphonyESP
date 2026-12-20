/**
 * @file app_proto.h
 * @brief Shared protocol parser, used to link APP and CTRL layers
 */
#ifndef APP_PROTO_H
#define APP_PROTO_H

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "app_sys.h"

/**
 * @brief Error code returned by parser
 */
typedef enum {
  APP_PROTO_OK = 0,
  APP_PROTO_ERR_SYNTAX = -1,
  APP_PROTO_ERR_UNKNOWN_CMD = -2,
  APP_PROTO_ERR_MISSING_FIELD = -3,
  APP_PROTO_ERR_RANGE = -4,
  APP_PROTO_ERR_BUF_TOO_SMALL = -5,
} app_proto_err_t;

/**
 * @brief Top-level frame kind detected in a JSON line
 */
typedef enum {
  APP_PROTO_MSG_UNKNOWN = 0,
  APP_PROTO_MSG_CMD,
  APP_PROTO_MSG_EVT,
  APP_PROTO_MSG_RESP,
} app_proto_msg_type_t;

/* ---- API ---- */

app_proto_msg_type_t app_proto_detect_type(const char *line, size_t len);

/**
 * @brief JSON (\n) line parser to app_cmd_t signature.
 */
app_proto_err_t app_proto_parse_line(const char *line, size_t len,
                                     app_cmd_origin_t origin, int client_fd,
                                     app_cmd_t *out);

/**
 * @brief Parse WROOM event ("evt") or response ("status") line into app_evt_t.
 */
app_proto_err_t app_proto_parse_evt(const char *line, size_t len,
                                    app_evt_t *out);

/**
 * @brief Serialize APP_CMD_BT_* command to WROOM JSON (\n) line.
 */
int app_proto_serialize_cmd(const app_cmd_t *cmd, char *out, size_t out_cap);

int app_proto_serialize_ok(const app_cmd_t *cmd, char *out, size_t out_cap);

int app_proto_serialize_err(const app_cmd_t *cmd, app_proto_err_t err,
                            char *out, size_t out_cap);

int app_proto_serialize_evt(const app_evt_t *evt, char *out, size_t out_cap);

int app_proto_serialize_status(const app_status_t *status, char *out,
                               size_t out_cap);

const char *app_proto_err_to_str(app_proto_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* APP_PROTO_H */
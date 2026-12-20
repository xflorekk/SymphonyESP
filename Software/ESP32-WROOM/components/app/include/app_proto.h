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
 * @brief Error code reutrned by parser
 *
 * @note Should be used by CTRL, to determine, should cmd be sent to APP queue
 */
typedef enum {
  APP_PROTO_OK = 0,
  APP_PROTO_ERR_SYNTAX = -1,
  APP_PROTO_ERR_UNKNOWN_CMD = -2,
  APP_PROTO_ERR_MISSING_FIELD = -3,
  APP_PROTO_ERR_RANGE = -4,
  APP_PROTO_ERR_BUF_TOO_SMALL = -5,
} app_proto_err_t;

/* ---- API ----*/

/**
 * @brief JSON (\n) line parser to app_cmd_t signature.
 */
app_proto_err_t app_proto_parse_line(const char *line, size_t len,
                                     app_cmd_origin_t origin, int client_fd,
                                     app_cmd_t *out);

/**
 * @brief Serialize ACK for command
 */
int app_proto_serialize_ok(const app_cmd_t *cmd, char *out, size_t out_cap);

/**
 *
 */
int app_proto_serialize_err(const app_cmd_t *cmd, app_proto_err_t err,
                            char *out, size_t out_cap);

/**
 *
 */
int app_proto_serialize_evt(const app_evt_t *evt, char *out, size_t out_cap);

/**
 */
int app_proto_serialize_status(const app_status_t *status, char *out,
                               size_t out_cap);

int app_proto_serialize_evt_ex(const app_evt_t *evt, const app_status_t *status,
                               app_state_t state, char *out, size_t out_cap);

int app_proto_serialize_vol_resp(uint32_t req_id, const app_status_t *status,
                                 char *out, size_t out_cap);

int app_proto_serialize_fmt_resp(uint32_t req_id, const app_status_t *status,
                                 char *out, size_t out_cap);

int app_proto_serialize_meta_resp(uint32_t req_id, const app_status_t *status,
                                  char *out, size_t out_cap);

/**
 *
 */
const char *app_proto_err_to_str(app_proto_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* APP_PROTO_H */
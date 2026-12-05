/**
 * @file app_proto.h
 *
 * współdzielony parser protokołu
 */

#ifndef APP_PROTO_H
#define APP_PROTO_H

#ifdef __cplusplus
extern "C" {
#endif

#include "app_cmd.h"
#include <stddef.h>

typedef enum {
  APP_PROTO_OK = 0,
  APP_PROTO_ERR_SYNTAX,
  APP_PROTO_ERR_UNKNOWN_CMD,
  APP_PROTO_ERR_MISSING_FIELD,
  APP_PROTO_ERR_RANGE,
  APP_PROTO_ERR_BUF_TOO_SMALL,
} app_proto_err_t;

/* API */

/**
 * @brief Parsuje linię JSON (bez '\n') do struktury komendy.
 *
 * @param[in]  line       Bufor z linią (NUL-terminowany lub nie; patrz len).
 * @param[in]  len        Długość linii bez '\n'.
 * @param[in]  origin     Źródło komendy (SRV / UART / INTERNAL).
 * @param[in]  client_id  fd klienta TCP (SRV) lub -1 (UART/INTERNAL).
 * @param[out] out        Wypełniona komenda (id, origin, client_id, req_id,
 *                        args). Nie może być NULL.
 *
 * @return APP_PROTO_OK lub kod błędu składni/semantyki.
 *
 * @note Błędy składniowe należy odesłać przez
 *       app_proto_serialize_err(NULL, err, ...) – APP nie jest angażowany.
 */
app_proto_err_t app_proto_parse_line(const char *line, size_t len,
                                     app_origin_t origin, int client_id,
                                     app_cmd_t *out);

/**
 * @brief Serializuje potwierdzenie (ACK) dla komendy.
 *
 * @return >=0: liczba bajtów zapisanych (bez NUL); <0: -app_proto_err_t.
 */
int app_proto_serialize_ok(const app_cmd_t *cmd, char *out, size_t out_cap);

/**
 * @brief Serializuje błąd. @p cmd może być NULL (błąd składni).
 *
 * @return >=0: liczba bajtów; <0: -app_proto_err_t.
 */
int app_proto_serialize_err(const app_cmd_t *cmd, app_proto_err_t err,
                            char *out, size_t out_cap);

/**
 * @brief Serializuje zdarzenie (broadcast do klientów).
 */
app_proto_err_t app_proto_serialize_evt(const app_evt_t *evt, char *out,
                                        size_t out_cap);

/**
 * @brief Serializuje snapshot telemetrii (odpowiedź na GET_DIAG).
 */
app_proto_err_t app_proto_serialize_data(const app_data_t *data, char *out,
                                         size_t out_cap);

const char *app_proto_err_to_str(app_proto_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* APP_PROTO_H*/
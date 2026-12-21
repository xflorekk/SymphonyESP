/**
 * @file app_json.h
 * @brief Lightweight, zero-allocation JSON line scanner and writer.
 *
 * @note Strictly bounded by input `len` and output `cap`.
 *       Does not require input lines to be NUL-terminated.
 */
#ifndef APP_JSON_H
#define APP_JSON_H

#include "app_types.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef APP_JSON_MAX_DEPTH
#define APP_JSON_MAX_DEPTH 16U
#endif

typedef enum {
  APP_JSON_VAL_STRING = 0,
  APP_JSON_VAL_NUMBER,
  APP_JSON_VAL_BOOL,
  APP_JSON_VAL_NULL,
  APP_JSON_VAL_OBJECT,
  APP_JSON_VAL_ARRAY,
} app_json_val_type_t;

typedef struct {
  const char *ptr;
  size_t len;
  app_json_val_type_t type;
} app_json_val_t;

typedef struct {
  char *buf;
  size_t cap;
  size_t pos;
  app_err_code_t err;
  bool ok;
} app_json_writer_t;

/* ====================================================================
 * 1. Scanner / Reader API (no malloc, strictly bounded by `len`)
 * ==================================================================== */

/**
 * @brief Finds a top-level key inside a JSON object and validates full syntax.
 *
 * Keys are matched literally (ASCII, without unescaping).
 * On duplicate keys, the last occurrence wins.
 *
 * @return APP_ERR_OK if the object syntax is valid (check @p *found),
 *         or APP_ERR_SYNTAX on malformed JSON / nesting > APP_JSON_MAX_DEPTH.
 */
app_err_code_t app_json_find_key(const char *obj, size_t len, const char *key,
                                 app_json_val_t *out_val, bool *found);

/**
 * @brief Unescapes a JSON string value into @p out (UTF-8, NUL-terminated).
 *
 * Supports \", \\, \/, \b, \f, \n, \r, \t, and \uXXXX (incl. surrogate pairs).
 * Rejects \u0000 and unpaired surrogates with APP_ERR_SYNTAX.
 * Returns APP_ERR_RANGE if the decoded string exceeds @p out_cap - 1
 * or is empty when @p allow_empty is false.
 */
app_err_code_t app_json_parse_str(const app_json_val_t *val, char *out,
                                  size_t out_cap, bool allow_empty);

/**
 * @brief Parses a strict RFC 8259 decimal integer into int32_t.
 */
app_err_code_t app_json_parse_i32(const app_json_val_t *val, int32_t *out);

/**
 * @brief Parses a strict RFC 8259 non-negative decimal integer into uint32_t.
 */
app_err_code_t app_json_parse_u32(const app_json_val_t *val, uint32_t *out);

/**
 * @brief Parses a JSON boolean literal (true / false).
 */
app_err_code_t app_json_parse_bool(const app_json_val_t *val, bool *out);

/* Convenience wrappers combining app_json_find_key + app_json_parse_* */

app_err_code_t app_json_get_req_str(const char *obj, size_t len,
                                    const char *key, char *out, size_t out_cap,
                                    bool allow_empty);

app_err_code_t app_json_get_opt_str(const char *obj, size_t len,
                                    const char *key, char *out, size_t out_cap,
                                    bool allow_empty, bool *found);

app_err_code_t app_json_get_req_i32(const char *obj, size_t len,
                                    const char *key, int32_t *out);

app_err_code_t app_json_get_opt_i32(const char *obj, size_t len,
                                    const char *key, int32_t *out, bool *found);

app_err_code_t app_json_get_req_u32(const char *obj, size_t len,
                                    const char *key, uint32_t *out);

app_err_code_t app_json_get_opt_u32(const char *obj, size_t len,
                                    const char *key, uint32_t *out,
                                    bool *found);

app_err_code_t app_json_get_opt_bool(const char *obj, size_t len,
                                     const char *key, bool *out, bool *found);

/* ====================================================================
 * 2. Writer / Serializer API (sticky error, always NUL-terminated)
 * ==================================================================== */

void app_json_writer_init(app_json_writer_t *w, char *buf, size_t cap);

bool app_json_write_fmt(app_json_writer_t *w, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/**
 * @brief Appends @p src wrapped in double quotes with RFC 8259 escaping.
 *
 * Reads at most @p max_src_len bytes (stops earlier on '\0').
 * NULL @p src is written as "".
 */
bool app_json_write_str(app_json_writer_t *w, const char *src,
                        size_t max_src_len);

/**
 * @brief Returns written length (>= 0, excluding '\0'),
 *        or negative -(int)APP_ERR_BUF_TOO_SMALL on overflow / invalid buffer.
 */
int app_json_writer_finish(const app_json_writer_t *w);

#ifdef __cplusplus
}
#endif

#endif /* APP_JSON_H */
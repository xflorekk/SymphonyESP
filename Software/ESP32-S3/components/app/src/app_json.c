/**
 * @file app_json.c
 * @brief Lightweight, zero-allocation JSON line scanner and writer.
 */

#include "app_json.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ====================================================================
 * 1. Internal helpers
 * ==================================================================== */

static inline bool is_ws(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char *skip_ws(const char *p, const char *end) {
  while (p < end && is_ws(*p)) {
    p++;
  }
  return p;
}

static int hex_digit(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

static bool parse_hex4(const char *p, const char *end, uint32_t *out) {
  if ((size_t)(end - p) < 4U) {
    return false;
  }
  uint32_t val = 0;
  for (int i = 0; i < 4; i++) {
    int d = hex_digit(p[i]);
    if (d < 0) {
      return false;
    }
    val = (val << 4) | (uint32_t)d;
  }
  *out = val;
  return true;
}

static bool encode_utf8(uint32_t cp, char *out, size_t out_cap, size_t *w) {
  size_t need = 0;
  if (cp <= 0x7FU) {
    need = 1U;
  } else if (cp <= 0x7FFU) {
    need = 2U;
  } else if (cp <= 0xFFFFU) {
    need = 3U;
  } else if (cp <= 0x10FFFFU) {
    need = 4U;
  } else {
    return false;
  }

  if (need >= out_cap - *w) { /* Reserve 1 byte for '\0' */
    return false;
  }

  if (need == 1U) {
    out[(*w)++] = (char)cp;
  } else if (need == 2U) {
    out[(*w)++] = (char)(0xC0U | (cp >> 6));
    out[(*w)++] = (char)(0x80U | (cp & 0x3FU));
  } else if (need == 3U) {
    out[(*w)++] = (char)(0xE0U | (cp >> 12));
    out[(*w)++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[(*w)++] = (char)(0x80U | (cp & 0x3FU));
  } else {
    out[(*w)++] = (char)(0xF0U | (cp >> 18));
    out[(*w)++] = (char)(0x80U | ((cp >> 12) & 0x3FU));
    out[(*w)++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[(*w)++] = (char)(0x80U | (cp & 0x3FU));
  }
  return true;
}

/* On entry *pp points to the first char AFTER opening '"'.
 * On success *pp points AT the closing '"'. */
static bool scan_string_end(const char **pp, const char *end) {
  const char *p = *pp;
  while (p < end) {
    unsigned char c = (unsigned char)*p;
    if (c == '"') {
      *pp = p;
      return true;
    }
    if (c == '\\') {
      p++;
      if (p >= end) {
        return false;
      }
      switch (*p) {
      case '"':
      case '\\':
      case '/':
      case 'b':
      case 'f':
      case 'n':
      case 'r':
      case 't':
        p++;
        break;
      case 'u': {
        uint32_t dummy = 0;
        p++;
        if (!parse_hex4(p, end, &dummy)) {
          return false;
        }
        p += 4;
        break;
      }
      default:
        return false;
      }
      continue;
    }
    if (c < 0x20U) {
      return false;
    }
    p++;
  }
  return false;
}

/* On entry *pp points AT opening '{' or '['.
 * On success *pp points one byte PAST matching '}' or ']'. */
static bool scan_container_end(const char **pp, const char *end) {
  char stack[APP_JSON_MAX_DEPTH];
  size_t depth = 0;
  const char *p = *pp;

  while (p < end) {
    char c = *p;
    if (c == '"') {
      p++;
      if (!scan_string_end(&p, end)) {
        return false;
      }
      p++;
      continue;
    }
    if (c == '{' || c == '[') {
      if (depth >= APP_JSON_MAX_DEPTH) {
        return false;
      }
      stack[depth++] = (c == '{') ? '}' : ']';
    } else if (c == '}' || c == ']') {
      if (depth == 0 || stack[depth - 1U] != c) {
        return false;
      }
      depth--;
      if (depth == 0) {
        *pp = p + 1;
        return true;
      }
    }
    p++;
  }
  return false;
}

static bool is_all_digits(const char *p, size_t len) {
  if (len == 0) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    if (p[i] < '0' || p[i] > '9') {
      return false;
    }
  }
  return true;
}

static bool writer_put_bytes(app_json_writer_t *w, const char *src, size_t n) {
  if (!w || !w->ok) {
    return false;
  }
  if (n >= w->cap - w->pos) { /* Reserve 1 byte for '\0' */
    w->ok = false;
    w->err = APP_ERR_BUF_TOO_SMALL;
    return false;
  }
  if (n > 0) {
    memcpy(w->buf + w->pos, src, n);
    w->pos += n;
  }
  w->buf[w->pos] = '\0';
  return true;
}

/* ====================================================================
 * 2. Scanner / Reader API
 * ==================================================================== */

app_err_code_t app_json_find_key(const char *obj, size_t len, const char *key,
                                 app_json_val_t *out_val, bool *found) {
  if (found) {
    *found = false;
  }
  if (!obj || !key || !out_val || !found || len == 0) {
    return APP_ERR_SYNTAX;
  }

  const char *p = obj;
  const char *end = obj + len;
  size_t key_target_len = strlen(key);

  p = skip_ws(p, end);
  if (p >= end || *p != '{') {
    return APP_ERR_SYNTAX;
  }
  p++;
  p = skip_ws(p, end);

  if (p < end && *p == '}') {
    p++;
    p = skip_ws(p, end);
    return (p == end) ? APP_ERR_OK : APP_ERR_SYNTAX;
  }

  while (p < end) {
    p = skip_ws(p, end);
    if (p >= end || *p != '"') {
      return APP_ERR_SYNTAX;
    }
    p++;
    const char *key_start = p;
    if (!scan_string_end(&p, end)) {
      return APP_ERR_SYNTAX;
    }
    size_t key_len = (size_t)(p - key_start);
    p++;

    p = skip_ws(p, end);
    if (p >= end || *p != ':') {
      return APP_ERR_SYNTAX;
    }
    p++;
    p = skip_ws(p, end);
    if (p >= end) {
      return APP_ERR_SYNTAX;
    }

    app_json_val_t val = {0};
    if (*p == '"') {
      p++;
      val.type = APP_JSON_VAL_STRING;
      val.ptr = p;
      if (!scan_string_end(&p, end)) {
        return APP_ERR_SYNTAX;
      }
      val.len = (size_t)(p - val.ptr);
      p++;
    } else if (*p == '{' || *p == '[') {
      val.type = (*p == '{') ? APP_JSON_VAL_OBJECT : APP_JSON_VAL_ARRAY;
      val.ptr = p;
      if (!scan_container_end(&p, end)) {
        return APP_ERR_SYNTAX;
      }
      val.len = (size_t)(p - val.ptr);
    } else {
      val.ptr = p;
      while (p < end && !is_ws(*p) && *p != ',' && *p != '}') {
        p++;
      }
      val.len = (size_t)(p - val.ptr);
      if (val.len == 0) {
        return APP_ERR_SYNTAX;
      }
      if ((val.len == 4U && memcmp(val.ptr, "true", 4U) == 0) ||
          (val.len == 5U && memcmp(val.ptr, "false", 5U) == 0)) {
        val.type = APP_JSON_VAL_BOOL;
      } else if (val.len == 4U && memcmp(val.ptr, "null", 4U) == 0) {
        val.type = APP_JSON_VAL_NULL;
      } else if (*val.ptr == '-' || (*val.ptr >= '0' && *val.ptr <= '9')) {
        val.type = APP_JSON_VAL_NUMBER;
      } else {
        return APP_ERR_SYNTAX;
      }
    }

    if (key_len == key_target_len &&
        memcmp(key_start, key, key_target_len) == 0) {
      *out_val = val;
      *found = true;
    }

    p = skip_ws(p, end);
    if (p < end && *p == ',') {
      p++;
      continue;
    }
    if (p < end && *p == '}') {
      p++;
      p = skip_ws(p, end);
      return (p == end) ? APP_ERR_OK : APP_ERR_SYNTAX;
    }
    return APP_ERR_SYNTAX;
  }

  return APP_ERR_SYNTAX;
}

app_err_code_t app_json_parse_str(const app_json_val_t *val, char *out,
                                  size_t out_cap, bool allow_empty) {
  if (!val || val->type != APP_JSON_VAL_STRING) {
    return APP_ERR_SYNTAX;
  }
  if (!out || out_cap == 0) {
    return APP_ERR_BUF_TOO_SMALL;
  }

  size_t w = 0;
  const char *p = val->ptr;
  const char *end = val->ptr + val->len;

  while (p < end) {
    unsigned char uc = (unsigned char)*p++;
    if (uc < 0x20U) {
      return APP_ERR_SYNTAX;
    }

    if (uc == '\\') {
      if (p >= end) {
        return APP_ERR_SYNTAX;
      }
      char esc = *p++;
      char ch = 0;
      switch (esc) {
      case '"':
        ch = '"';
        break;
      case '\\':
        ch = '\\';
        break;
      case '/':
        ch = '/';
        break;
      case 'b':
        ch = '\b';
        break;
      case 'f':
        ch = '\f';
        break;
      case 'n':
        ch = '\n';
        break;
      case 'r':
        ch = '\r';
        break;
      case 't':
        ch = '\t';
        break;
      case 'u': {
        uint32_t cp = 0;
        if (!parse_hex4(p, end, &cp)) {
          return APP_ERR_SYNTAX;
        }
        p += 4;
        if (cp == 0) {
          return APP_ERR_SYNTAX; /* Disallow embedded NUL */
        }
        if (cp >= 0xDC00U && cp <= 0xDFFFU) {
          return APP_ERR_SYNTAX; /* Unpaired low surrogate */
        }
        if (cp >= 0xD800U && cp <= 0xDBFFU) {
          if ((size_t)(end - p) < 2U || p[0] != '\\' || p[1] != 'u') {
            return APP_ERR_SYNTAX;
          }
          uint32_t lo = 0;
          if (!parse_hex4(p + 2, end, &lo) || lo < 0xDC00U || lo > 0xDFFFU) {
            return APP_ERR_SYNTAX;
          }
          p += 6;
          cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
        }
        if (!encode_utf8(cp, out, out_cap, &w)) {
          return APP_ERR_RANGE;
        }
        continue;
      }
      default:
        return APP_ERR_SYNTAX;
      }
      if (w + 1U >= out_cap) {
        return APP_ERR_RANGE;
      }
      out[w++] = ch;
      continue;
    }

    if (w + 1U >= out_cap) {
      return APP_ERR_RANGE;
    }
    out[w++] = (char)uc;
  }

  out[w] = '\0';
  if (!allow_empty && w == 0) {
    return APP_ERR_RANGE;
  }
  return APP_ERR_OK;
}

app_err_code_t app_json_parse_i32(const app_json_val_t *val, int32_t *out) {
  if (!val || !out || val->type != APP_JSON_VAL_NUMBER || val->len == 0) {
    return APP_ERR_SYNTAX;
  }

  bool neg = (val->ptr[0] == '-');
  const char *digits = neg ? (val->ptr + 1) : val->ptr;
  size_t dlen = neg ? (val->len - 1U) : val->len;

  if (!is_all_digits(digits, dlen)) {
    return APP_ERR_SYNTAX;
  }
  if (dlen > 1U && digits[0] == '0') {
    return APP_ERR_SYNTAX; /* RFC 8259 forbids leading zeros */
  }

  uint32_t limit = neg ? ((uint32_t)INT32_MAX + 1U) : (uint32_t)INT32_MAX;
  uint32_t acc = 0;
  for (size_t i = 0; i < dlen; i++) {
    uint32_t d = (uint32_t)(digits[i] - '0');
    if (acc > (limit - d) / 10U) {
      return APP_ERR_RANGE;
    }
    acc = acc * 10U + d;
  }

  if (neg) {
    *out = (acc == (uint32_t)INT32_MAX + 1U) ? INT32_MIN : -(int32_t)acc;
  } else {
    *out = (int32_t)acc;
  }
  return APP_ERR_OK;
}

app_err_code_t app_json_parse_u32(const app_json_val_t *val, uint32_t *out) {
  if (!val || !out || val->type != APP_JSON_VAL_NUMBER || val->len == 0) {
    return APP_ERR_SYNTAX;
  }

  if (val->ptr[0] == '-') {
    if (!is_all_digits(val->ptr + 1, val->len - 1U)) {
      return APP_ERR_SYNTAX;
    }
    if (val->len > 2U && val->ptr[1] == '0') {
      return APP_ERR_SYNTAX;
    }
    return APP_ERR_RANGE;
  }

  if (!is_all_digits(val->ptr, val->len)) {
    return APP_ERR_SYNTAX;
  }
  if (val->len > 1U && val->ptr[0] == '0') {
    return APP_ERR_SYNTAX; /* RFC 8259 forbids leading zeros */
  }

  uint32_t acc = 0;
  for (size_t i = 0; i < val->len; i++) {
    uint32_t d = (uint32_t)(val->ptr[i] - '0');
    if (acc > (UINT32_MAX - d) / 10U) {
      return APP_ERR_RANGE;
    }
    acc = acc * 10U + d;
  }

  *out = acc;
  return APP_ERR_OK;
}

app_err_code_t app_json_parse_bool(const app_json_val_t *val, bool *out) {
  if (!val || !out || val->type != APP_JSON_VAL_BOOL) {
    return APP_ERR_SYNTAX;
  }
  if (val->len == 4U && memcmp(val->ptr, "true", 4U) == 0) {
    *out = true;
    return APP_ERR_OK;
  }
  if (val->len == 5U && memcmp(val->ptr, "false", 5U) == 0) {
    *out = false;
    return APP_ERR_OK;
  }
  return APP_ERR_SYNTAX;
}

app_err_code_t app_json_get_req_str(const char *obj, size_t len,
                                    const char *key, char *out, size_t out_cap,
                                    bool allow_empty) {
  app_json_val_t val;
  bool found = false;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, &found);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (!found) {
    return APP_ERR_MISSING_FIELD;
  }
  return app_json_parse_str(&val, out, out_cap, allow_empty);
}

app_err_code_t app_json_get_opt_str(const char *obj, size_t len,
                                    const char *key, char *out, size_t out_cap,
                                    bool allow_empty, bool *found) {
  if (!found) {
    return APP_ERR_SYNTAX;
  }
  app_json_val_t val;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, found);
  if (err != APP_ERR_OK || !(*found)) {
    return err;
  }
  return app_json_parse_str(&val, out, out_cap, allow_empty);
}

app_err_code_t app_json_get_req_i32(const char *obj, size_t len,
                                    const char *key, int32_t *out) {
  app_json_val_t val;
  bool found = false;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, &found);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (!found) {
    return APP_ERR_MISSING_FIELD;
  }
  return app_json_parse_i32(&val, out);
}

app_err_code_t app_json_get_opt_i32(const char *obj, size_t len,
                                    const char *key, int32_t *out,
                                    bool *found) {
  if (!found) {
    return APP_ERR_SYNTAX;
  }
  app_json_val_t val;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, found);
  if (err != APP_ERR_OK || !(*found)) {
    return err;
  }
  return app_json_parse_i32(&val, out);
}

app_err_code_t app_json_get_req_u32(const char *obj, size_t len,
                                    const char *key, uint32_t *out) {
  app_json_val_t val;
  bool found = false;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, &found);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (!found) {
    return APP_ERR_MISSING_FIELD;
  }
  return app_json_parse_u32(&val, out);
}

app_err_code_t app_json_get_opt_u32(const char *obj, size_t len,
                                    const char *key, uint32_t *out,
                                    bool *found) {
  if (!found) {
    return APP_ERR_SYNTAX;
  }
  app_json_val_t val;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, found);
  if (err != APP_ERR_OK || !(*found)) {
    return err;
  }
  return app_json_parse_u32(&val, out);
}

app_err_code_t app_json_get_opt_bool(const char *obj, size_t len,
                                     const char *key, bool *out, bool *found) {
  if (!found) {
    return APP_ERR_SYNTAX;
  }
  app_json_val_t val;
  app_err_code_t err = app_json_find_key(obj, len, key, &val, found);
  if (err != APP_ERR_OK || !(*found)) {
    return err;
  }
  return app_json_parse_bool(&val, out);
}

/* ====================================================================
 * 3. Writer / Serializer API
 * ==================================================================== */

void app_json_writer_init(app_json_writer_t *w, char *buf, size_t cap) {
  if (!w) {
    return;
  }
  w->buf = buf;
  w->cap = cap;
  w->pos = 0;

  if (!buf || cap == 0) {
    w->ok = false;
    w->err = APP_ERR_BUF_TOO_SMALL;
    return;
  }

  buf[0] = '\0';
  w->ok = true;
  w->err = APP_ERR_OK;
}

bool app_json_write_fmt(app_json_writer_t *w, const char *fmt, ...) {
  if (!w || !w->ok || !fmt) {
    return false;
  }

  size_t avail = w->cap - w->pos;
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(w->buf + w->pos, avail, fmt, args);
  va_end(args);

  if (n < 0 || (size_t)n >= avail) {
    w->buf[w->pos] = '\0'; /* Revert partial output */
    w->ok = false;
    w->err = APP_ERR_BUF_TOO_SMALL;
    return false;
  }

  w->pos += (size_t)n;
  return true;
}

bool app_json_write_str(app_json_writer_t *w, const char *src,
                        size_t max_src_len) {
  static const char hex[] = "0123456789abcdef";

  if (!writer_put_bytes(w, "\"", 1U)) {
    return false;
  }

  if (src) {
    for (size_t i = 0; i < max_src_len && src[i] != '\0'; i++) {
      unsigned char c = (unsigned char)src[i];
      const char *esc = NULL;
      size_t esc_len = 0;
      char ubuf[6];

      switch (c) {
      case '"':
        esc = "\\\"";
        esc_len = 2U;
        break;
      case '\\':
        esc = "\\\\";
        esc_len = 2U;
        break;
      case '\b':
        esc = "\\b";
        esc_len = 2U;
        break;
      case '\f':
        esc = "\\f";
        esc_len = 2U;
        break;
      case '\n':
        esc = "\\n";
        esc_len = 2U;
        break;
      case '\r':
        esc = "\\r";
        esc_len = 2U;
        break;
      case '\t':
        esc = "\\t";
        esc_len = 2U;
        break;
      default:
        if (c < 0x20U) {
          ubuf[0] = '\\';
          ubuf[1] = 'u';
          ubuf[2] = '0';
          ubuf[3] = '0';
          ubuf[4] = hex[(c >> 4) & 0x0FU];
          ubuf[5] = hex[c & 0x0FU];
          esc = ubuf;
          esc_len = 6U;
        } else {
          char ch = (char)c;
          if (!writer_put_bytes(w, &ch, 1U)) {
            return false;
          }
          continue;
        }
        break;
      }

      if (!writer_put_bytes(w, esc, esc_len)) {
        return false;
      }
    }
  }

  return writer_put_bytes(w, "\"", 1U);
}

int app_json_writer_finish(const app_json_writer_t *w) {
  if (!w || !w->buf || w->cap == 0) {
    return -(int)APP_ERR_BUF_TOO_SMALL;
  }
  if (!w->ok) {
    return -(int)w->err;
  }
  if (w->pos > (size_t)INT_MAX) {
    return -(int)APP_ERR_BUF_TOO_SMALL;
  }
  return (int)w->pos;
}
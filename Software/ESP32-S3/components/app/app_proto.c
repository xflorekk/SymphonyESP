/**
 * @file app_proto.c
 * @brief Light parser and serializer for JSON (\n) line protocol
 *
 * @note Zero dynamic allocation (malloc). Strictly bounded by `len`.
 */

#include "app_proto.h"
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_PROTO_MAX_RATE 384000U
#define APP_PROTO_MAX_CHANNELS 8
#define APP_PROTO_MAX_BITS 32

/* ====================================================================
 * 1. Helper functions for parser (no malloc, strictly bounded by `len`)
 * ==================================================================== */

typedef enum {
  JSON_VAL_STRING,
  JSON_VAL_NUMBER,
  JSON_VAL_BOOL,
  JSON_VAL_NULL,
  JSON_VAL_OBJECT,
  JSON_VAL_ARRAY,
} json_val_type_t;

typedef struct {
  const char *ptr;
  size_t len;
  json_val_type_t type;
} json_val_t;

static inline bool is_ws(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char *skip_ws(const char *p, const char *end) {
  while (p < end && is_ws(*p)) {
    p++;
  }
  return p;
}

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
      p++;
      continue;
    }
    if (c < 0x20) {
      return false;
    }
    p++;
  }
  return false;
}

static bool scan_container_end(const char **pp, const char *end) {
  const char *p = *pp;
  char open_ch = *p;
  char close_ch = (open_ch == '{') ? '}' : ']';
  int depth = 0;

  while (p < end) {
    if (*p == '"') {
      p++;
      if (!scan_string_end(&p, end)) {
        return false;
      }
      p++;
      continue;
    }
    if (*p == open_ch) {
      depth++;
    } else if (*p == close_ch) {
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

static app_proto_err_t json_find_key(const char *line, size_t len,
                                     const char *target_key,
                                     json_val_t *out_val, bool *found) {
  *found = false;
  const char *p = line;
  const char *end = line + len;
  size_t target_len = strlen(target_key);

  p = skip_ws(p, end);
  if (p >= end || *p != '{') {
    return APP_PROTO_ERR_SYNTAX;
  }
  p++;
  p = skip_ws(p, end);

  if (p < end && *p == '}') {
    p++;
    p = skip_ws(p, end);
    return (p == end) ? APP_PROTO_OK : APP_PROTO_ERR_SYNTAX;
  }

  while (p < end) {
    p = skip_ws(p, end);
    if (p >= end || *p != '"') {
      return APP_PROTO_ERR_SYNTAX;
    }
    p++;
    const char *key_start = p;
    if (!scan_string_end(&p, end)) {
      return APP_PROTO_ERR_SYNTAX;
    }
    size_t key_len = (size_t)(p - key_start);
    p++;

    p = skip_ws(p, end);
    if (p >= end || *p != ':') {
      return APP_PROTO_ERR_SYNTAX;
    }
    p++;

    p = skip_ws(p, end);
    if (p >= end) {
      return APP_PROTO_ERR_SYNTAX;
    }

    json_val_t val = {0};
    if (*p == '"') {
      p++;
      val.type = JSON_VAL_STRING;
      val.ptr = p;
      if (!scan_string_end(&p, end)) {
        return APP_PROTO_ERR_SYNTAX;
      }
      val.len = (size_t)(p - val.ptr);
      p++;
    } else if (*p == '{' || *p == '[') {
      val.type = (*p == '{') ? JSON_VAL_OBJECT : JSON_VAL_ARRAY;
      val.ptr = p;
      if (!scan_container_end(&p, end)) {
        return APP_PROTO_ERR_SYNTAX;
      }
      val.len = (size_t)(p - val.ptr);
    } else {
      val.ptr = p;
      while (p < end && !is_ws(*p) && *p != ',' && *p != '}') {
        p++;
      }
      val.len = (size_t)(p - val.ptr);
      if (val.len == 0) {
        return APP_PROTO_ERR_SYNTAX;
      }
      if ((val.len == 4 && memcmp(val.ptr, "true", 4) == 0) ||
          (val.len == 5 && memcmp(val.ptr, "false", 5) == 0)) {
        val.type = JSON_VAL_BOOL;
      } else if (val.len == 4 && memcmp(val.ptr, "null", 4) == 0) {
        val.type = JSON_VAL_NULL;
      } else if (*val.ptr == '-' || (*val.ptr >= '0' && *val.ptr <= '9')) {
        val.type = JSON_VAL_NUMBER;
      } else {
        return APP_PROTO_ERR_SYNTAX;
      }
    }

    if (key_len == target_len &&
        memcmp(key_start, target_key, target_len) == 0) {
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
      return (p == end) ? APP_PROTO_OK : APP_PROTO_ERR_SYNTAX;
    }
    return APP_PROTO_ERR_SYNTAX;
  }

  return APP_PROTO_ERR_SYNTAX;
}

static app_proto_err_t json_copy_string(const json_val_t *val, char *out,
                                        size_t out_cap, bool allow_empty) {
  if (!val || val->type != JSON_VAL_STRING) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  size_t w = 0;
  const char *p = val->ptr;
  const char *end = val->ptr + val->len;

  while (p < end) {
    char ch = *p++;
    if (ch == '\\') {
      if (p >= end) {
        return APP_PROTO_ERR_SYNTAX;
      }
      char esc = *p++;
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
      default:
        return APP_PROTO_ERR_SYNTAX;
      }
    }
    if (w + 1 >= out_cap) {
      return APP_PROTO_ERR_RANGE;
    }
    out[w++] = ch;
  }

  out[w] = '\0';
  if (!allow_empty && w == 0) {
    return APP_PROTO_ERR_RANGE;
  }
  return APP_PROTO_OK;
}

static app_proto_err_t json_parse_int(const json_val_t *val, int *out) {
  if (!val || val->type != JSON_VAL_NUMBER || val->len == 0) {
    return APP_PROTO_ERR_SYNTAX;
  }

  char buf[32];
  if (val->len >= sizeof(buf)) {
    return APP_PROTO_ERR_RANGE;
  }
  memcpy(buf, val->ptr, val->len);
  buf[val->len] = '\0';

  size_t i = (buf[0] == '-') ? 1 : 0;
  if (i == val->len) {
    return APP_PROTO_ERR_SYNTAX;
  }
  for (; i < val->len; i++) {
    if (buf[i] < '0' || buf[i] > '9') {
      return APP_PROTO_ERR_SYNTAX;
    }
  }

  errno = 0;
  char *endptr = NULL;
  long parsed = strtol(buf, &endptr, 10);
  if (*endptr != '\0') {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (errno == ERANGE || parsed < INT_MIN || parsed > INT_MAX) {
    return APP_PROTO_ERR_RANGE;
  }

  *out = (int)parsed;
  return APP_PROTO_OK;
}

static app_proto_err_t json_parse_u32(const json_val_t *val, uint32_t *out) {
  if (!val || val->type != JSON_VAL_NUMBER || val->len == 0) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (val->ptr[0] == '-') {
    return APP_PROTO_ERR_RANGE;
  }

  char buf[32];
  if (val->len >= sizeof(buf)) {
    return APP_PROTO_ERR_RANGE;
  }
  memcpy(buf, val->ptr, val->len);
  buf[val->len] = '\0';

  for (size_t i = 0; i < val->len; i++) {
    if (buf[i] < '0' || buf[i] > '9') {
      return APP_PROTO_ERR_SYNTAX;
    }
  }

  errno = 0;
  char *endptr = NULL;
  unsigned long parsed = strtoul(buf, &endptr, 10);
  if (*endptr != '\0') {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (errno == ERANGE || parsed > UINT32_MAX) {
    return APP_PROTO_ERR_RANGE;
  }

  *out = (uint32_t)parsed;
  return APP_PROTO_OK;
}

static app_proto_err_t json_get_req_str(const char *line, size_t len,
                                        const char *key, char *out,
                                        size_t out_cap, bool allow_empty) {
  json_val_t val;
  bool found = false;
  app_proto_err_t err = json_find_key(line, len, key, &val, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (!found) {
    return APP_PROTO_ERR_MISSING_FIELD;
  }
  return json_copy_string(&val, out, out_cap, allow_empty);
}

static app_proto_err_t json_get_opt_str(const char *line, size_t len,
                                        const char *key, char *out,
                                        size_t out_cap, bool allow_empty,
                                        bool *found) {
  json_val_t val;
  app_proto_err_t err = json_find_key(line, len, key, &val, found);
  if (err != APP_PROTO_OK || !(*found)) {
    return err;
  }
  return json_copy_string(&val, out, out_cap, allow_empty);
}

static app_proto_err_t json_get_req_int(const char *line, size_t len,
                                        const char *key, int *out) {
  json_val_t val;
  bool found = false;
  app_proto_err_t err = json_find_key(line, len, key, &val, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (!found) {
    return APP_PROTO_ERR_MISSING_FIELD;
  }
  return json_parse_int(&val, out);
}

static app_proto_err_t json_get_opt_int(const char *line, size_t len,
                                        const char *key, int *out,
                                        bool *found) {
  json_val_t val;
  app_proto_err_t err = json_find_key(line, len, key, &val, found);
  if (err != APP_PROTO_OK || !(*found)) {
    return err;
  }
  return json_parse_int(&val, out);
}

static app_proto_err_t json_get_opt_u32(const char *line, size_t len,
                                        const char *key, uint32_t *out,
                                        bool *found) {
  json_val_t val;
  app_proto_err_t err = json_find_key(line, len, key, &val, found);
  if (err != APP_PROTO_OK || !(*found)) {
    return err;
  }
  return json_parse_u32(&val, out);
}

static app_proto_err_t parse_optional_codec(const char *line, size_t len,
                                            app_codec_t *out_codec) {
  json_val_t val;
  bool found = false;
  app_proto_err_t err = json_find_key(line, len, "codec", &val, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (!found) {
    *out_codec = APP_CODEC_NONE;
    return APP_PROTO_OK;
  }

  char codec_str[16];
  err = json_copy_string(&val, codec_str, sizeof(codec_str), false);
  if (err != APP_PROTO_OK) {
    return err;
  }

  if (strcmp(codec_str, "mp3") == 0) {
    *out_codec = APP_CODEC_MP3;
  } else if (strcmp(codec_str, "aac") == 0) {
    *out_codec = APP_CODEC_AAC;
  } else if (strcmp(codec_str, "pcm") == 0) {
    *out_codec = APP_CODEC_PCM;
  } else if (strcmp(codec_str, "none") == 0) {
    *out_codec = APP_CODEC_NONE;
  } else {
    return APP_PROTO_ERR_RANGE;
  }
  return APP_PROTO_OK;
}

static app_proto_err_t parse_bt_vol_fields(const char *obj, size_t len,
                                           app_evt_t *out) {
  int vol_per = 0;
  int vol_abs = 0;
  bool found = false;

  app_proto_err_t err = json_get_opt_int(obj, len, "vol_per", &vol_per, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (found && (vol_per < 0 || vol_per > 100)) {
    return APP_PROTO_ERR_RANGE;
  }

  err = json_get_opt_int(obj, len, "vol_abs", &vol_abs, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (found && (vol_abs < 0 || vol_abs > 127)) {
    return APP_PROTO_ERR_RANGE;
  }

  out->evt_id = APP_EVT_BT_VOLUME_CHANGED;
  out->args.bt.vol.vol_per = (uint8_t)vol_per;
  out->args.bt.vol.vol_abs = (uint8_t)vol_abs;
  return APP_PROTO_OK;
}

static app_proto_err_t parse_bt_fmt_fields(const char *obj, size_t len,
                                           app_evt_t *out) {
  uint32_t rate = 0;
  int ch = 0;
  int bits = 0;
  bool found = false;

  app_proto_err_t err = json_get_opt_u32(obj, len, "rate", &rate, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (found && rate > APP_PROTO_MAX_RATE) {
    return APP_PROTO_ERR_RANGE;
  }

  err = json_get_opt_int(obj, len, "ch", &ch, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (found && (ch < 0 || ch > APP_PROTO_MAX_CHANNELS)) {
    return APP_PROTO_ERR_RANGE;
  }

  err = json_get_opt_int(obj, len, "bits", &bits, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (found && (bits < 0 || bits > APP_PROTO_MAX_BITS)) {
    return APP_PROTO_ERR_RANGE;
  }

  out->evt_id = APP_EVT_BT_FORMAT_CHANGED;
  out->args.bt.fmt.sample_rate = rate;
  out->args.bt.fmt.channels = (uint8_t)ch;
  out->args.bt.fmt.bits = (uint8_t)bits;
  return APP_PROTO_OK;
}

static app_proto_err_t parse_bt_meta_fields(const char *obj, size_t len,
                                            app_evt_t *out) {
  int mask = 0;
  bool found = false;

  app_proto_err_t err = json_get_opt_int(obj, len, "mask", &mask, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (found && (mask < 0 || mask > 255)) {
    return APP_PROTO_ERR_RANGE;
  }

  out->evt_id = APP_EVT_BT_METADATA_CHANGED;
  out->args.bt.meta.meta_mask = (uint8_t)mask;

  err = json_get_opt_str(obj, len, "title", out->args.bt.meta.title,
                         sizeof(out->args.bt.meta.title), true, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }

  err = json_get_opt_str(obj, len, "artist", out->args.bt.meta.artist,
                         sizeof(out->args.bt.meta.artist), true, &found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  return APP_PROTO_OK;
}

static const char *codec_to_str(app_codec_t codec) {
  switch (codec) {
  case APP_CODEC_MP3:
    return "mp3";
  case APP_CODEC_AAC:
    return "aac";
  case APP_CODEC_PCM:
    return "pcm";
  case APP_CODEC_NONE:
  default:
    return "none";
  }
}

static bool append_fmt(char *out, size_t out_cap, size_t *pos, const char *fmt,
                       ...) {
  if (*pos >= out_cap) {
    return false;
  }
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(out + *pos, out_cap - *pos, fmt, args);
  va_end(args);
  if (n < 0 || (size_t)n >= out_cap - *pos) {
    return false;
  }
  *pos += (size_t)n;
  return true;
}

static bool append_json_str(char *out, size_t out_cap, size_t *pos,
                            const char *src, size_t max_src_len) {
  if (!append_fmt(out, out_cap, pos, "\"")) {
    return false;
  }
  for (size_t i = 0; i < max_src_len && src[i] != '\0'; i++) {
    unsigned char c = (unsigned char)src[i];
    bool ok = false;
    switch (c) {
    case '"':
      ok = append_fmt(out, out_cap, pos, "\\\"");
      break;
    case '\\':
      ok = append_fmt(out, out_cap, pos, "\\\\");
      break;
    case '\b':
      ok = append_fmt(out, out_cap, pos, "\\b");
      break;
    case '\f':
      ok = append_fmt(out, out_cap, pos, "\\f");
      break;
    case '\n':
      ok = append_fmt(out, out_cap, pos, "\\n");
      break;
    case '\r':
      ok = append_fmt(out, out_cap, pos, "\\r");
      break;
    case '\t':
      ok = append_fmt(out, out_cap, pos, "\\t");
      break;
    default:
      if (c < 0x20) {
        ok = append_fmt(out, out_cap, pos, "\\u%04x", c);
      } else {
        if (*pos + 1 >= out_cap) {
          return false;
        }
        out[(*pos)++] = (char)c;
        out[*pos] = '\0';
        ok = true;
      }
      break;
    }
    if (!ok) {
      return false;
    }
  }
  return append_fmt(out, out_cap, pos, "\"");
}

/* ====================================================================
 * 2. API - Type detection & Parser
 * ==================================================================== */

app_proto_msg_type_t app_proto_detect_type(const char *line, size_t len) {
  if (!line || len == 0) {
    return APP_PROTO_MSG_UNKNOWN;
  }

  json_val_t val;
  bool found = false;

  if (json_find_key(line, len, "cmd", &val, &found) != APP_PROTO_OK) {
    return APP_PROTO_MSG_UNKNOWN;
  }
  if (found) {
    return APP_PROTO_MSG_CMD;
  }

  if (json_find_key(line, len, "evt", &val, &found) == APP_PROTO_OK && found) {
    return APP_PROTO_MSG_EVT;
  }

  if (json_find_key(line, len, "status", &val, &found) == APP_PROTO_OK &&
      found) {
    return APP_PROTO_MSG_RESP;
  }

  return APP_PROTO_MSG_UNKNOWN;
}

app_proto_err_t app_proto_parse_line(const char *line, size_t len,
                                     app_cmd_origin_t origin, int client_fd,
                                     app_cmd_t *out) {
  if (!line || !out || len == 0) {
    return APP_PROTO_ERR_SYNTAX;
  }

  memset(out, 0, sizeof(*out));
  out->origin = origin;
  out->client_fd = client_fd;

  json_val_t id_val;
  bool id_found = false;
  app_proto_err_t err = json_find_key(line, len, "id", &id_val, &id_found);
  if (err != APP_PROTO_OK) {
    return err;
  }
  if (id_found) {
    err = json_parse_u32(&id_val, &out->req_id);
    if (err != APP_PROTO_OK) {
      return err;
    }
  }

  char cmd_str[32];
  err = json_get_req_str(line, len, "cmd", cmd_str, sizeof(cmd_str), false);
  if (err != APP_PROTO_OK) {
    return err;
  }

  if (strcmp(cmd_str, "play_tcp") == 0) {
    out->cmd_id = APP_CMD_PLAY_TCP_STREAM;

    err = json_get_req_str(line, len, "host", out->args.tcp_stream.host,
                           sizeof(out->args.tcp_stream.host), false);
    if (err != APP_PROTO_OK) {
      return err;
    }

    int port_val = 0;
    err = json_get_req_int(line, len, "port", &port_val);
    if (err != APP_PROTO_OK) {
      return err;
    }
    if (port_val <= 0 || port_val > 65535) {
      return APP_PROTO_ERR_RANGE;
    }
    out->args.tcp_stream.port = (uint16_t)port_val;

    err = parse_optional_codec(line, len, &out->args.tcp_stream.codec);
    if (err != APP_PROTO_OK) {
      return err;
    }

  } else if (strcmp(cmd_str, "play_radio") == 0) {
    out->cmd_id = APP_CMD_PLAY_NET_RADIO;

    err = json_get_req_str(line, len, "url", out->args.net_radio.url,
                           sizeof(out->args.net_radio.url), false);
    if (err != APP_PROTO_OK) {
      return err;
    }

    err = parse_optional_codec(line, len, &out->args.net_radio.codec);
    if (err != APP_PROTO_OK) {
      return err;
    }

  } else if (strcmp(cmd_str, "play_i2s") == 0) {
    out->cmd_id = APP_CMD_PLAY_I2S_DIN;

    uint32_t rate = 0;
    bool found = false;
    err = json_get_opt_u32(line, len, "rate", &rate, &found);
    if (err != APP_PROTO_OK) {
      return err;
    }
    if (found) {
      if (rate == 0 || rate > APP_PROTO_MAX_RATE) {
        return APP_PROTO_ERR_RANGE;
      }
      out->args.i2s_din.sample_rate = rate;
    }

    int ch = 0;
    err = json_get_opt_int(line, len, "ch", &ch, &found);
    if (err != APP_PROTO_OK) {
      return err;
    }
    if (found) {
      if (ch <= 0 || ch > APP_PROTO_MAX_CHANNELS) {
        return APP_PROTO_ERR_RANGE;
      }
      out->args.i2s_din.channels = (uint8_t)ch;
    }

    int bits = 0;
    err = json_get_opt_int(line, len, "bits", &bits, &found);
    if (err != APP_PROTO_OK) {
      return err;
    }
    if (found) {
      if (bits <= 0 || bits > APP_PROTO_MAX_BITS) {
        return APP_PROTO_ERR_RANGE;
      }
      out->args.i2s_din.bits = (uint8_t)bits;
    }

  } else if (strcmp(cmd_str, "play") == 0) {
    out->cmd_id = APP_CMD_PLAY;
  } else if (strcmp(cmd_str, "stop") == 0) {
    out->cmd_id = APP_CMD_STOP;
  } else if (strcmp(cmd_str, "pause") == 0) {
    out->cmd_id = APP_CMD_PAUSE;
  } else if (strcmp(cmd_str, "resume") == 0) {
    out->cmd_id = APP_CMD_RESUME;
  } else if (strcmp(cmd_str, "set_vol") == 0) {
    out->cmd_id = APP_CMD_SET_VOLUME;

    int vol = 0;
    err = json_get_req_int(line, len, "val", &vol);
    if (err != APP_PROTO_OK) {
      return err;
    }
    if (vol < 0 || vol > 100) {
      return APP_PROTO_ERR_RANGE;
    }
    out->args.audio.volume = (uint8_t)vol;

  } else if (strcmp(cmd_str, "status") == 0) {
    out->cmd_id = APP_CMD_GET_STATUS;
  } else if (strcmp(cmd_str, "diag") == 0) {
    out->cmd_id = APP_CMD_GET_DIAG;

  } else if (strcmp(cmd_str, "bt_start") == 0) {
    out->cmd_id = APP_CMD_BT_START;
  } else if (strcmp(cmd_str, "bt_stop") == 0) {
    out->cmd_id = APP_CMD_BT_STOP;
  } else if (strcmp(cmd_str, "bt_play") == 0) {
    out->cmd_id = APP_CMD_BT_PLAY;
  } else if (strcmp(cmd_str, "bt_pause") == 0) {
    out->cmd_id = APP_CMD_BT_PAUSE;
  } else if (strcmp(cmd_str, "bt_audio_stop") == 0) {
    out->cmd_id = APP_CMD_BT_STOP_AUDIO;
  } else if (strcmp(cmd_str, "bt_set_vol") == 0) {
    out->cmd_id = APP_CMD_BT_SET_VOLUME;

    int vol = 0;
    err = json_get_req_int(line, len, "val", &vol);
    if (err != APP_PROTO_OK) {
      return err;
    }
    if (vol < 0 || vol > 100) {
      return APP_PROTO_ERR_RANGE;
    }
    out->args.audio.volume = (uint8_t)vol;

  } else if (strcmp(cmd_str, "bt_get_vol") == 0) {
    out->cmd_id = APP_CMD_BT_GET_VOLUME;
  } else if (strcmp(cmd_str, "bt_get_meta") == 0) {
    out->cmd_id = APP_CMD_BT_GET_METADATA;
  } else if (strcmp(cmd_str, "bt_get_fmt") == 0) {
    out->cmd_id = APP_CMD_BT_GET_AUDIO_FORMAT;
  } else {
    return APP_PROTO_ERR_UNKNOWN_CMD;
  }

  return APP_PROTO_OK;
}

app_proto_err_t app_proto_parse_evt(const char *line, size_t len,
                                    app_evt_t *out) {
  if (!line || !out || len == 0) {
    return APP_PROTO_ERR_SYNTAX;
  }

  memset(out, 0, sizeof(*out));

  bool ts_found = false;
  app_proto_err_t err =
      json_get_opt_u32(line, len, "ts", &out->timestamp_ms, &ts_found);
  if (err != APP_PROTO_OK) {
    return err;
  }

  /* 1. Event asynchroniczny z WROOM ("evt") */
  char evt_str[32];
  bool evt_found = false;
  err = json_get_opt_str(line, len, "evt", evt_str, sizeof(evt_str), false,
                         &evt_found);
  if (err != APP_PROTO_OK) {
    return err;
  }

  if (evt_found) {
    if (strcmp(evt_str, "bt_connecting") == 0) {
      out->evt_id = APP_EVT_BT_CONNECTING;
    } else if (strcmp(evt_str, "bt_connected") == 0) {
      out->evt_id = APP_EVT_BT_CONNECTED;
    } else if (strcmp(evt_str, "bt_disconnecting") == 0) {
      out->evt_id = APP_EVT_BT_DISCONNECTING;
    } else if (strcmp(evt_str, "bt_disconnected") == 0) {
      out->evt_id = APP_EVT_BT_DISCONNECTED;
    } else if (strcmp(evt_str, "audio_vol_changed") == 0) {
      return parse_bt_vol_fields(line, len, out);
    } else if (strcmp(evt_str, "audio_fmt_changed") == 0) {
      return parse_bt_fmt_fields(line, len, out);
    } else if (strcmp(evt_str, "audio_meta_changed") == 0) {
      return parse_bt_meta_fields(line, len, out);
    } else if (strcmp(evt_str, "audio_state_changed") == 0) {
      int st = 0;
      bool st_found = false;
      err = json_get_opt_int(line, len, "state", &st, &st_found);
      if (err != APP_PROTO_OK) {
        return err;
      }
      if (st_found && (st < 0 || st > 255)) {
        return APP_PROTO_ERR_RANGE;
      }
      out->evt_id = APP_EVT_BT_AUDIO_STATE_CHANGED;
      out->args.bt.audio_state = (uint8_t)st;
    } else if (strcmp(evt_str, "pipe_state") == 0) {
      out->evt_id = APP_EVT_BT_PIPE_STATE_CHANGED;
    } else if (strcmp(evt_str, "pipe_fmt") == 0) {
      out->evt_id = APP_EVT_BT_PIPE_FORMAT_CHANGED;
    } else if (strcmp(evt_str, "pipe_err") == 0) {
      out->evt_id = APP_EVT_BT_PIPE_ERROR;
    } else {
      return APP_PROTO_ERR_UNKNOWN_CMD;
    }
    return APP_PROTO_OK;
  }

  /* 2. Odpowiedź ACK/ERR/data z WROOM ("status") */
  char status_str[16];
  err = json_get_req_str(line, len, "status", status_str, sizeof(status_str),
                         false);
  if (err != APP_PROTO_OK) {
    return err;
  }

  uint32_t req_id = 0;
  bool id_found = false;
  err = json_get_opt_u32(line, len, "id", &req_id, &id_found);
  if (err != APP_PROTO_OK) {
    return err;
  }

  if (strcmp(status_str, "err") == 0) {
    char msg_tmp[64] = {0};
    bool msg_found = false;
    (void)json_get_opt_str(line, len, "msg", msg_tmp, sizeof(msg_tmp), true,
                           &msg_found);
    out->evt_id = APP_EVT_BT_CMD_ERR;
    out->args.bt.resp.req_id = req_id;
    strlcpy(out->args.bt.resp.msg, msg_tmp, sizeof(out->args.bt.resp.msg));
    return APP_PROTO_OK;
  }

  if (strcmp(status_str, "ok") != 0) {
    return APP_PROTO_ERR_SYNTAX;
  }

  json_val_t data_val;
  bool data_found = false;
  err = json_find_key(line, len, "data", &data_val, &data_found);
  if (err != APP_PROTO_OK) {
    return err;
  }

  if (data_found && data_val.type == JSON_VAL_OBJECT) {
    json_val_t probe;
    bool has_key = false;

    if (json_find_key(data_val.ptr, data_val.len, "vol_per", &probe,
                      &has_key) == APP_PROTO_OK &&
        has_key) {
      return parse_bt_vol_fields(data_val.ptr, data_val.len, out);
    }
    if (json_find_key(data_val.ptr, data_val.len, "rate", &probe, &has_key) ==
            APP_PROTO_OK &&
        has_key) {
      return parse_bt_fmt_fields(data_val.ptr, data_val.len, out);
    }
    if (json_find_key(data_val.ptr, data_val.len, "mask", &probe, &has_key) ==
            APP_PROTO_OK &&
        has_key) {
      return parse_bt_meta_fields(data_val.ptr, data_val.len, out);
    }
  }

  out->evt_id = APP_EVT_BT_CMD_ACK;
  out->args.bt.resp.req_id = req_id;
  return APP_PROTO_OK;
}

/* ====================================================================
 * 3. API - Serializer (always terminated with '\n')
 * ==================================================================== */

int app_proto_serialize_cmd(const app_cmd_t *cmd, char *out, size_t out_cap) {
  if (!cmd) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  int len = 0;
  unsigned long id = (unsigned long)cmd->req_id;

  switch (cmd->cmd_id) {
  case APP_CMD_BT_START:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"bt_start\"}\n", id);
    break;
  case APP_CMD_BT_STOP:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"bt_stop\"}\n", id);
    break;
  case APP_CMD_BT_PLAY:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"play\"}\n", id);
    break;
  case APP_CMD_BT_PAUSE:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"pause\"}\n", id);
    break;
  case APP_CMD_BT_STOP_AUDIO:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"stop\"}\n", id);
    break;
  case APP_CMD_BT_SET_VOLUME:
    if (cmd->args.audio.volume > 100) {
      return APP_PROTO_ERR_RANGE;
    }
    len =
        snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"set_vol\",\"val\":%u}\n",
                 id, (unsigned int)cmd->args.audio.volume);
    break;
  case APP_CMD_BT_GET_VOLUME:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"get_vol\"}\n", id);
    break;
  case APP_CMD_BT_GET_METADATA:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"get_meta\"}\n", id);
    break;
  case APP_CMD_BT_GET_AUDIO_FORMAT:
    len = snprintf(out, out_cap, "{\"id\":%lu,\"cmd\":\"get_fmt\"}\n", id);
    break;
  default:
    return APP_PROTO_ERR_UNKNOWN_CMD;
  }

  if (len < 0) {
    return APP_PROTO_ERR_SYNTAX;
  }
  return ((size_t)len >= out_cap) ? APP_PROTO_ERR_BUF_TOO_SMALL : len;
}

int app_proto_serialize_ok(const app_cmd_t *cmd, char *out, size_t out_cap) {
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  uint32_t id = cmd ? cmd->req_id : 0;
  int len = snprintf(out, out_cap, "{\"id\":%lu,\"status\":\"ok\"}\n",
                     (unsigned long)id);
  if (len < 0) {
    return APP_PROTO_ERR_SYNTAX;
  }
  return ((size_t)len >= out_cap) ? APP_PROTO_ERR_BUF_TOO_SMALL : len;
}

int app_proto_serialize_err(const app_cmd_t *cmd, app_proto_err_t err,
                            char *out, size_t out_cap) {
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  uint32_t id = cmd ? cmd->req_id : 0;
  int len =
      snprintf(out, out_cap, "{\"id\":%lu,\"status\":\"err\",\"msg\":\"%s\"}\n",
               (unsigned long)id, app_proto_err_to_str(err));
  if (len < 0) {
    return APP_PROTO_ERR_SYNTAX;
  }
  return ((size_t)len >= out_cap) ? APP_PROTO_ERR_BUF_TOO_SMALL : len;
}

int app_proto_serialize_evt(const app_evt_t *evt, char *out, size_t out_cap) {
  if (!evt) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  size_t pos = 0;
  unsigned long ts = (unsigned long)evt->timestamp_ms;
  bool ok = false;

  switch (evt->evt_id) {
  case APP_EVT_PIPELINE_STATE_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"pipe_state\",\"ts\":%lu,\"state\":%d}\n", ts,
                    (int)evt->args.pipeline.new_state);
    break;
  case APP_EVT_PIPELINE_FORMAT_CHANGED:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"pipe_fmt\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_PIPELINE_EOS:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"pipe_eos\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_PIPELINE_ERROR:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"pipe_err\",\"ts\":%lu,\"code\":%d}\n", ts,
                    (int)evt->args.err.code);
    break;
  case APP_EVT_WIFI_GOT_IP:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"wifi_got_ip\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_WIFI_LOST_IP:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"wifi_lost_ip\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_WIFI_CONNECTED:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"wifi_conn\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_WIFI_DISCONNECTED:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"wifi_disc\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_CTRL_SRV_NEW_CLIENT:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"srv_client_new\",\"ts\":%lu,\"fd\":%d}\n", ts,
                    evt->args.ctrl_srv.client_fd);
    break;
  case APP_EVT_CTRL_SRV_DELETE_CLIENT:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"srv_client_del\",\"ts\":%lu,\"fd\":%d}\n", ts,
                    evt->args.ctrl_srv.client_fd);
    break;
  case APP_EVT_DESTROY_REQ:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"destroy_req\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_AUDIO_VOLUME_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"vol_changed\",\"ts\":%lu,\"vol\":%u}\n", ts,
                    (unsigned int)evt->args.audio.new_volume);
    break;
  case APP_EVT_AUDIO_SOURCE_CHANGED:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"audio_src\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_AUDIO_EOS:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"audio_eos\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_AUDIO_ERROR:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"audio_err\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_AUDIO_FORMAT_CHANGED:
    ok = append_fmt(out, out_cap, &pos, "{\"evt\":\"audio_fmt\",\"ts\":%lu}\n",
                    ts);
    break;
  case APP_EVT_AUDIO_STATE_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"audio_state\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_CONNECTING:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_connecting\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_CONNECTED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_connected\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_DISCONNECTING:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_disconnecting\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_DISCONNECTED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_disconnected\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_VOLUME_CHANGED:
    ok = append_fmt(
        out, out_cap, &pos,
        "{\"evt\":\"bt_vol\",\"ts\":%lu,\"vol_per\":%u,\"vol_abs\":%u}\n", ts,
        (unsigned int)evt->args.bt.vol.vol_per,
        (unsigned int)evt->args.bt.vol.vol_abs);
    break;
  case APP_EVT_BT_FORMAT_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_fmt\",\"ts\":%lu,\"rate\":%lu,\"ch\":%u,"
                    "\"bits\":%u}\n",
                    ts, (unsigned long)evt->args.bt.fmt.sample_rate,
                    (unsigned int)evt->args.bt.fmt.channels,
                    (unsigned int)evt->args.bt.fmt.bits);
    break;
  case APP_EVT_BT_METADATA_CHANGED:
    ok =
        append_fmt(out, out_cap, &pos,
                   "{\"evt\":\"bt_meta\",\"ts\":%lu,\"mask\":%u,\"title\":", ts,
                   (unsigned int)evt->args.bt.meta.meta_mask) &&
        append_json_str(out, out_cap, &pos, evt->args.bt.meta.title,
                        sizeof(evt->args.bt.meta.title)) &&
        append_fmt(out, out_cap, &pos, ",\"artist\":") &&
        append_json_str(out, out_cap, &pos, evt->args.bt.meta.artist,
                        sizeof(evt->args.bt.meta.artist)) &&
        append_fmt(out, out_cap, &pos, "}\n");
    break;
  case APP_EVT_BT_AUDIO_STATE_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_audio_state\",\"ts\":%lu,\"state\":%u}\n",
                    ts, (unsigned int)evt->args.bt.audio_state);
    break;
  case APP_EVT_BT_PIPE_STATE_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_pipe_state\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_PIPE_FORMAT_CHANGED:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_pipe_fmt\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_PIPE_ERROR:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_pipe_err\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_BT_CMD_ACK:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_ack\",\"ts\":%lu,\"id\":%lu}\n", ts,
                    (unsigned long)evt->args.bt.resp.req_id);
    break;
  case APP_EVT_BT_CMD_ERR:
    ok = append_fmt(out, out_cap, &pos,
                    "{\"evt\":\"bt_err\",\"ts\":%lu,\"id\":%lu,\"msg\":", ts,
                    (unsigned long)evt->args.bt.resp.req_id) &&
         append_json_str(out, out_cap, &pos, evt->args.bt.resp.msg,
                         sizeof(evt->args.bt.resp.msg)) &&
         append_fmt(out, out_cap, &pos, "}\n");
    break;
  default:
    return APP_PROTO_ERR_UNKNOWN_CMD;
  }

  return ok ? (int)pos : APP_PROTO_ERR_BUF_TOO_SMALL;
}

int app_proto_serialize_status(const app_status_t *status, char *out,
                               size_t out_cap) {
  if (!status) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  size_t pos = 0;
  if (!append_fmt(out, out_cap, &pos,
                  "{\"status\":\"ok\",\"data\":{\"state\":%d,\"uptime\":%lu,"
                  "\"vol\":%u,\"fmt\":{\"rate\":%lu,\"ch\":%u,\"bits\":%u},"
                  "\"tcp\":{\"active\":%s,\"host\":",
                  (int)status->app_state, (unsigned long)status->uptime_ms,
                  (unsigned int)status->audio.volume,
                  (unsigned long)status->format.sample_rate,
                  (unsigned int)status->format.channels,
                  (unsigned int)status->format.bits,
                  status->tcp_stream.active ? "true" : "false")) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_json_str(out, out_cap, &pos, status->tcp_stream.host,
                       sizeof(status->tcp_stream.host))) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_fmt(out, out_cap, &pos,
                  ",\"port\":%u,\"codec\":\"%s\"},"
                  "\"radio\":{\"active\":%s,\"url\":",
                  (unsigned int)status->tcp_stream.port,
                  codec_to_str(status->tcp_stream.codec),
                  status->net_radio.active ? "true" : "false")) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_json_str(out, out_cap, &pos, status->net_radio.url,
                       sizeof(status->net_radio.url))) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_fmt(
          out, out_cap, &pos,
          ",\"codec\":\"%s\"},\"i2s\":{\"active\":%s},"
          "\"bt\":{\"state\":%d,\"audio_state\":%u,"
          "\"vol_per\":%u,\"vol_abs\":%u,"
          "\"fmt\":{\"rate\":%lu,\"ch\":%u,\"bits\":%u},"
          "\"meta\":{\"mask\":%u,\"title\":",
          codec_to_str(status->net_radio.codec),
          status->i2s_din.active ? "true" : "false", (int)status->bt.state,
          (unsigned int)status->bt.audio_state,
          (unsigned int)status->bt.vol_per, (unsigned int)status->bt.vol_abs,
          (unsigned long)status->bt.sample_rate,
          (unsigned int)status->bt.channels, (unsigned int)status->bt.bits,
          (unsigned int)status->bt.meta_mask)) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_json_str(out, out_cap, &pos, status->bt.title,
                       sizeof(status->bt.title))) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_fmt(out, out_cap, &pos, ",\"artist\":")) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_json_str(out, out_cap, &pos, status->bt.artist,
                       sizeof(status->bt.artist))) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  if (!append_fmt(out, out_cap, &pos, "}}}}\n")) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  return (int)pos;
}

const char *app_proto_err_to_str(app_proto_err_t err) {
  switch (err) {
  case APP_PROTO_OK:
    return "ok";
  case APP_PROTO_ERR_SYNTAX:
    return "syntax_err";
  case APP_PROTO_ERR_UNKNOWN_CMD:
    return "unknown_cmd";
  case APP_PROTO_ERR_MISSING_FIELD:
    return "missing_field";
  case APP_PROTO_ERR_RANGE:
    return "out_of_range";
  case APP_PROTO_ERR_BUF_TOO_SMALL:
    return "buf_too_small";
  default:
    return "unknown_err";
  }
}
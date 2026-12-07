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

/* Przesuwa *pp na zamykający '"' (pomijając znaki escape). */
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
      return false; /* Surowe znaki kontrolne są niedozwolone w stringu JSON */
    }
    p++;
  }
  return false;
}

/* Przesuwa *pp za zamykający '}' lub ']' z uwzględnieniem zagnieżdżeń i
 * stringów. */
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

/* Skanuje główny obiekt JSON, waliduje składnię i szuka klucza na poziomie 1.
 */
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
    /* 1. Klucz */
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
    p++; /* pomiń '"' */

    /* 2. Dwukropek */
    p = skip_ws(p, end);
    if (p >= end || *p != ':') {
      return APP_PROTO_ERR_SYNTAX;
    }
    p++;

    /* 3. Wartość */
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
      p++; /* pomiń '"' */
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

    /* 4. Przecinek lub koniec obiektu */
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
      return APP_PROTO_ERR_RANGE; /* Za długi ciąg względem docelowego pola */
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
 * 2. API - Parser
 * ==================================================================== */

app_proto_err_t app_proto_parse_line(const char *line, size_t len,
                                     app_cmd_origin_t origin, int client_fd,
                                     app_cmd_t *out) {
  if (!line || !out || len == 0) {
    return APP_PROTO_ERR_SYNTAX;
  }

  memset(out, 0, sizeof(*out));
  out->origin = origin;
  out->client_fd = client_fd;

  /* Opcjonalne ID zapytania (przydatne do korelacji ACK/NACK) */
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

  /* Wymagana nazwa komendy */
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
  } else {
    return APP_PROTO_ERR_UNKNOWN_CMD;
  }

  return APP_PROTO_OK;
}

/* ====================================================================
 * 3. API - Serializer (always terminated with '\n')
 * ==================================================================== */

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
  if ((size_t)len >= out_cap) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }
  return len;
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
  if ((size_t)len >= out_cap) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }
  return len;
}

int app_proto_serialize_evt(const app_evt_t *evt, char *out, size_t out_cap) {
  if (!evt) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if (!out || out_cap == 0) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }

  int len = 0;
  unsigned long ts = (unsigned long)evt->timestamp_ms;

  switch (evt->evt_id) {
  case APP_EVT_PIPELINE_STATE_CHANGED:
    len = snprintf(out, out_cap,
                   "{\"evt\":\"pipe_state\",\"ts\":%lu,\"state\":%d}\n", ts,
                   (int)evt->args.pipeline.new_state);
    break;
  case APP_EVT_PIPELINE_FORMAT_CHANGED:
    len = snprintf(out, out_cap, "{\"evt\":\"pipe_fmt\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_PIPELINE_EOS:
    len = snprintf(out, out_cap, "{\"evt\":\"pipe_eos\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_PIPELINE_ERROR:
    len = snprintf(out, out_cap,
                   "{\"evt\":\"pipe_err\",\"ts\":%lu,\"code\":%d}\n", ts,
                   (int)evt->args.err.code);
    break;
  case APP_EVT_WIFI_GOT_IP:
    len = snprintf(out, out_cap, "{\"evt\":\"wifi_got_ip\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_WIFI_LOST_IP:
    len = snprintf(out, out_cap, "{\"evt\":\"wifi_lost_ip\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_WIFI_CONNECTED:
    len = snprintf(out, out_cap, "{\"evt\":\"wifi_conn\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_WIFI_DISCONNECTED:
    len = snprintf(out, out_cap, "{\"evt\":\"wifi_disc\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_CTRL_SRV_NEW_CLIENT:
    len = snprintf(out, out_cap,
                   "{\"evt\":\"srv_client_new\",\"ts\":%lu,\"fd\":%d}\n", ts,
                   evt->args.ctrl_srv.client_fd);
    break;
  case APP_EVT_CTRL_SRV_DELETE_CLIENT:
    len = snprintf(out, out_cap,
                   "{\"evt\":\"srv_client_del\",\"ts\":%lu,\"fd\":%d}\n", ts,
                   evt->args.ctrl_srv.client_fd);
    break;
  case APP_EVT_DESTROY_REQ:
    len = snprintf(out, out_cap, "{\"evt\":\"destroy_req\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_AUDIO_VOLUME_CHANGED:
    len = snprintf(out, out_cap,
                   "{\"evt\":\"vol_changed\",\"ts\":%lu,\"vol\":%u}\n", ts,
                   (unsigned int)evt->args.audio.new_volume);
    break;
  default:
    return APP_PROTO_ERR_UNKNOWN_CMD;
  }

  if (len < 0) {
    return APP_PROTO_ERR_SYNTAX;
  }
  if ((size_t)len >= out_cap) {
    return APP_PROTO_ERR_BUF_TOO_SMALL;
  }
  return len;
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

  if (!append_fmt(out, out_cap, &pos, ",\"codec\":\"%s\"}}}\n",
                  codec_to_str(status->net_radio.codec))) {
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
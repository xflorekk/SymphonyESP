/**
 * @file app_proto.c
 * @brief Lekki parser i serializator protokołu JSON (linia po linii).
 *
 * @note Brak dynamicznej alokacji (malloc). Parsowanie opiera się na
 *       wyszukiwaniu kluczy (strstr) i kopiowaniu wartości do buforów.
 */

#include "app_proto.h"
#include "app_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ====================================================================
 * 1. Funkcje pomocnicze do parsowania (bez malloca)
 * ==================================================================== */

/* Zwraca wskaźnik na pierwszy znak wartości dla danego klucza.
 * Przykład: json_find_value(line, "cmd") na {"cmd":"play"} zwróci wskaźnik na
 * '"'.
 */
static const char *json_find_value(const char *json, const char *key) {
  if (!json || !key)
    return NULL;
  char search[64];
  // Szukamy wzorca: "klucz":
  snprintf(search, sizeof(search), "\"%s\":", key);
  const char *p = strstr(json, search);
  if (!p)
    return NULL;

  p += strlen(search);
  // Pomijamy białe znaki (spacje, tabulatory)
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  return p;
}

/* Wyciąga string z cudzysłowów. Zwraca true przy sukcesie. */
static bool json_get_string(const char *json, const char *key, char *out,
                            size_t out_cap) {
  const char *p = json_find_value(json, key);
  if (!p || *p != '"')
    return false;

  p++; // pomiń początkowy cudzysłów
  const char *end = strchr(p, '"');
  if (!end)
    return false; // brak zamykającego cudzysłowu

  size_t len = end - p;
  if (len >= out_cap) {
    len = out_cap - 1; // ucinamy, by zmieścić '\0'
  }
  memcpy(out, p, len);
  out[len] = '\0';
  return true;
}

/* Wyciąga liczbę całkowitą. Zwraca true przy sukcesie. */
static bool json_get_int(const char *json, const char *key, int *out) {
  const char *p = json_find_value(json, key);
  if (!p)
    return false;

  char *endptr;
  long val = strtol(p, &endptr, 10);
  if (endptr == p)
    return false; // brak cyfr

  *out = (int)val;
  return true;
}

/* Wyciąga uint32_t (np. req_id). */
static bool json_get_u32(const char *json, const char *key, uint32_t *out) {
  const char *p = json_find_value(json, key);
  if (!p)
    return false;

  char *endptr;
  unsigned long val = strtoul(p, &endptr, 10);
  if (endptr == p)
    return false;

  *out = (uint32_t)val;
  return true;
}

/* Mapowanie stringa na kodek (adec_codec_t) */
static adec_codec_t parse_codec(const char *str) {
  if (strncmp(str, "mp3", 4) == 0)
    return ADEC_CODEC_MP3;
  if (strncmp(str, "aac", 4) == 0)
    return ADEC_CODEC_AAC;
  if (strncmp(str, "flac", 5) == 0)
    return ADEC_CODEC_FLAC;
  if (strncmp(str, "wav", 4) == 0)
    return ADEC_CODEC_WAV;
  return -1;
}

/* ====================================================================
 * 2. Główny parser
 * ==================================================================== */

app_proto_err_t app_proto_parse_line(const char *line, size_t len,
                                     app_origin_t origin, int client_fd,
                                     app_cmd_t *out) {
  if (!line || !out || len == 0) {
    return APP_PROTO_ERR_SYNTAX;
  }

  memset(out, 0, sizeof(*out));
  out->origin = origin;
  out->client_fd = client_fd;

  // Wyciągamy ID zapytania (opcjonalne, ale przydatne do ACK/NACK)
  json_get_u32(line, "id", &out->req_id);

  // Wyciągamy komendę (wymagane)
  char cmd_str[32];
  if (!json_get_string(line, "cmd", cmd_str, sizeof(cmd_str))) {
    return APP_PROTO_ERR_MISSING_FIELD;
  }

  // Mapowanie stringa komendy na enum i parsowanie argumentów
  if (strcmp(cmd_str, "play_tcp") == 0) {
    out->id = APP_CMD_PLAY_TCPSTREAM;
    if (!json_get_string(line, "host", out->args.tcp.host,
                         sizeof(out->args.tcp.host)))
      return APP_PROTO_ERR_MISSING_FIELD;

    int port_val = 0;
    if (!json_get_int(line, "port", &port_val))
      return APP_PROTO_ERR_MISSING_FIELD;
    if (port_val <= 0 || port_val > 65535)
      return APP_PROTO_ERR_RANGE;
    out->args.tcp.port = (uint16_t)port_val;

    char codec_str[16] = {0};
    json_get_string(line, "codec", codec_str, sizeof(codec_str));
    out->args.tcp.codec = parse_codec(codec_str);

  } else if (strcmp(cmd_str, "play_radio") == 0) {
    out->id = APP_CMD_PLAY_NETRADIO;
    if (!json_get_string(line, "url", out->args.radio.url,
                         sizeof(out->args.radio.url)))
      return APP_PROTO_ERR_MISSING_FIELD;

    char codec_str[16] = {0};
    json_get_string(line, "codec", codec_str, sizeof(codec_str));
    out->args.radio.codec = parse_codec(codec_str);

  } else if (strcmp(cmd_str, "play_i2s") == 0) {
    out->id = APP_CMD_PLAY_I2SRX;
    // Uproszczone parsowanie konfiguracji I2S - można rozbudować
    int rate = 0, bits = 0, mode = 0;
    if (!json_get_int(line, "rate", &rate) ||
        !json_get_int(line, "bits", &bits) ||
        !json_get_int(line, "mode", &mode)) {
      return APP_PROTO_ERR_MISSING_FIELD;
    }
    out->args.i2srx.cfg.rate = (uint32_t)rate;
    out->args.i2srx.cfg.bits = (uint8_t)bits;
    out->args.i2srx.cfg.mode = (uint8_t)mode;
    // frame_size zależy od bits i mode, można wyliczyć lub wymagać w JSON

  } else if (strcmp(cmd_str, "play") == 0) {
    out->id = APP_CMD_PLAY;
  } else if (strcmp(cmd_str, "stop") == 0) {
    out->id = APP_CMD_STOP;
  } else if (strcmp(cmd_str, "pause") == 0) {
    out->id = APP_CMD_PAUSE;
  } else if (strcmp(cmd_str, "resume") == 0) {
    out->id = APP_CMD_RESUME;
  } else if (strcmp(cmd_str, "set_vol") == 0) {
    out->id = APP_CMD_SET_VOLUME;
    int vol = -1;
    if (!json_get_int(line, "val", &vol))
      return APP_PROTO_ERR_MISSING_FIELD;
    if (vol < 0 || vol > 100)
      return APP_PROTO_ERR_RANGE;
    out->args.volume.percent = (uint8_t)vol;
  } else if (strcmp(cmd_str, "status") == 0) {
    out->id = APP_CMD_GET_STATUS;
  } else if (strcmp(cmd_str, "diag") == 0) {
    out->id = APP_CMD_GET_DIAG;
  } else {
    return APP_PROTO_ERR_UNKNOWN_CMD;
  }

  return APP_PROTO_OK;
}

/* ====================================================================
 * 3. Serializatory (zawsze kończą się znakiem '\n')
 * ==================================================================== */

int app_proto_serialize_ok(const app_cmd_t *cmd, char *out, size_t out_cap) {
  uint32_t id = cmd ? cmd->req_id : 0;
  int len = snprintf(out, out_cap, "{\"id\":%lu,\"status\":\"ok\"}\n",
                     (unsigned long)id);
  if (len < 0 || (size_t)len >= out_cap)
    return -APP_PROTO_ERR_BUF_TOO_SMALL;
  return len;
}

int app_proto_serialize_err(const app_cmd_t *cmd, app_proto_err_t err,
                            char *out, size_t out_cap) {
  uint32_t id = cmd ? cmd->req_id : 0;
  int len =
      snprintf(out, out_cap, "{\"id\":%lu,\"status\":\"err\",\"msg\":\"%s\"}\n",
               (unsigned long)id, app_proto_err_to_str(err));
  if (len < 0 || (size_t)len >= out_cap)
    return -APP_PROTO_ERR_BUF_TOO_SMALL;
  return len;
}

int app_proto_serialize_evt(const app_evt_t *evt, char *out, size_t out_cap) {
  if (!evt || !out)
    return -APP_PROTO_ERR_SYNTAX;
  int len = 0;

  switch (evt->id) {
  case APP_EVT_PIPE_STATE_CHANGED:
    len = snprintf(out, out_cap, "{\"evt\":\"pipe_state\",\"state\":%d}\n",
                   (int)evt->data.pipe.state);
    break;
  case APP_EVT_PIPE_EOS:
    len = snprintf(out, out_cap, "{\"evt\":\"pipe_eos\"}\n");
    break;
  case APP_EVT_PIPE_ERROR:
    len = snprintf(out, out_cap, "{\"evt\":\"pipe_err\",\"code\":%d}\n",
                   (int)evt->data.pipe.err);
    break;
  case APP_EVT_PIPE_FORMAT_CHANGED:
    len =
        snprintf(out, out_cap,
                 "{\"evt\":\"pipe_fmt\",\"rate\":%lu,\"ch\":%u,\"bits\":%u}\n",
                 (unsigned long)evt->data.pipe.info.sample_rate,
                 evt->data.pipe.info.channels, evt->data.pipe.info.bits);
    break;
  case APP_EVT_WIFI_STATUS:
    len = snprintf(out, out_cap, "{\"evt\":\"wifi\",\"conn\":%s}\n",
                   evt->data.wifi.connected ? "true" : "false");
    break;
  case APP_EVT_SAFE_ENTERED:
    len = snprintf(out, out_cap, "{\"evt\":\"safe\",\"reason\":%d}\n",
                   (int)evt->data.safe.reason);
    break;
  default:
    return -APP_PROTO_ERR_UNKNOWN_CMD;
  }

  if (len < 0 || (size_t)len >= out_cap)
    return -APP_PROTO_ERR_BUF_TOO_SMALL;
  return len;
}

int app_proto_serialize_data(const app_data_t *data, char *out,
                             size_t out_cap) {
  if (!data || !out)
    return -APP_PROTO_ERR_SYNTAX;

  // Serializujemy tylko najważniejsze pola (można rozbudować)
  int len =
      snprintf(out, out_cap,
               "{\"status\":\"ok\",\"data\":{\"state\":%d,\"uptime\":%lu,"
               "\"tracks\":%lu,\"eos\":%lu,\"src_err\":%lu,\"dec_err\":%lu,"
               "\"underruns\":%lu}}\n",
               (int)data->app_state, (unsigned long)data->uptime_ms,
               (unsigned long)data->pipeline_diag.tracks_played,
               (unsigned long)data->pipeline_diag.eos_cnt,
               (unsigned long)data->pipeline_diag.src_err_cnt,
               (unsigned long)data->pipeline_diag.dec_err_cnt,
               (unsigned long)data->pipeline_diag.pcm_underruns);

  if (len < 0 || (size_t)len >= out_cap)
    return -APP_PROTO_ERR_BUF_TOO_SMALL;
  return len;
}

/* ====================================================================
 * 4. Pomocnicze
 * ==================================================================== */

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
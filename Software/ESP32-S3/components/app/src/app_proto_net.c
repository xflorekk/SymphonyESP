/**
 * @file app_proto_net.c
 * @brief Northbound JSON protocol (PC <-> S3) and canonical enum strings.
 *
 * @note Pure C11, zero malloc, no direct FreeRTOS/ESP-IDF dependencies.
 */

#include "app_json.h"
#include "app_priv.h"
#include "app_proto.h"

#include <stdatomic.h>
#include <string.h>

#define APP_PROTO_ERR_DETAIL_MAX_LEN 128U

/* ====================================================================
 * 1. Internal helpers
 * ==================================================================== */

static app_err_code_t parse_codec_str(const char *s, app_codec_t *out) {
  if (strcmp(s, "none") == 0) {
    *out = APP_CODEC_NONE;
  } else if (strcmp(s, "mp3") == 0) {
    *out = APP_CODEC_MP3;
  } else if (strcmp(s, "aac") == 0) {
    *out = APP_CODEC_AAC;
  } else if (strcmp(s, "pcm") == 0) {
    *out = APP_CODEC_PCM;
  } else {
    return APP_ERR_RANGE;
  }
  return APP_ERR_OK;
}

static void write_fmt_obj(app_json_writer_t *w, const app_audio_fmt_t *fmt) {
  (void)app_json_write_fmt(w, "{\"rate\":%lu,\"ch\":%u,\"bits\":%u}",
                           (unsigned long)fmt->sample_rate,
                           (unsigned int)fmt->channels,
                           (unsigned int)fmt->bits);
}

static void write_meta_full_obj(app_json_writer_t *w,
                                const app_audio_meta_t *meta) {
  (void)app_json_write_fmt(w,
                           "{\"mask\":%u,\"title\":", (unsigned int)meta->mask);
  (void)app_json_write_str(w, meta->title, sizeof(meta->title));
  (void)app_json_write_fmt(w, ",\"artist\":");
  (void)app_json_write_str(w, meta->artist, sizeof(meta->artist));
  (void)app_json_write_fmt(w, "}");
}

static void write_meta_event_fields(app_json_writer_t *w,
                                    const app_audio_meta_t *meta) {
  (void)app_json_write_fmt(w, ",\"mask\":%u", (unsigned int)meta->mask);
  if ((meta->mask & APP_META_TITLE_SET) != 0U) {
    (void)app_json_write_fmt(w, ",\"title\":");
    (void)app_json_write_str(w, meta->title, sizeof(meta->title));
  }
  if ((meta->mask & APP_META_ARTIST_SET) != 0U) {
    (void)app_json_write_fmt(w, ",\"artist\":");
    (void)app_json_write_str(w, meta->artist, sizeof(meta->artist));
  }
}

/* ====================================================================
 * 2. Canonical enum -> string helpers (single source of truth)
 * ==================================================================== */

const char *app_proto_err_to_str(app_err_code_t code) {
  switch (code) {
  case APP_ERR_OK:
    return "ok";
  case APP_ERR_SYNTAX:
    return "syntax_err";
  case APP_ERR_UNKNOWN_CMD:
    return "unknown_cmd";
  case APP_ERR_MISSING_FIELD:
    return "missing_field";
  case APP_ERR_RANGE:
    return "out_of_range";
  case APP_ERR_BUF_TOO_SMALL:
    return "buf_too_small";
  case APP_ERR_BUSY:
    return "busy";
  case APP_ERR_INVALID_STATE:
    return "invalid_state";
  case APP_ERR_NOT_SUPPORTED:
    return "not_supported";
  case APP_ERR_UNAVAILABLE:
    return "unavailable";
  case APP_ERR_PIPE_FAIL:
    return "pipe_fail";
  case APP_ERR_UART_TX:
    return "uart_tx_fail";
  case APP_ERR_BT_ERR:
    return "bt_err";
  case APP_ERR_BT_TIMEOUT:
    return "bt_timeout";
  default:
    return "unknown_err";
  }
}

const char *app_proto_src_to_str(app_audio_src_t src) {
  switch (src) {
  case APP_SRC_SERVER:
    return "server";
  case APP_SRC_NET_RADIO:
    return "net_radio";
  case APP_SRC_BT:
    return "bt";
  case APP_SRC_NONE:
  default:
    return "none";
  }
}

const char *app_proto_codec_to_str(app_codec_t codec) {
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

const char *app_proto_play_state_to_str(app_play_state_t state) {
  switch (state) {
  case APP_PLAY_BUFFERING:
    return "buffering";
  case APP_PLAY_RUNNING:
    return "running";
  case APP_PLAY_PAUSED:
    return "paused";
  case APP_PLAY_ERROR:
    return "error";
  case APP_PLAY_IDLE:
  default:
    return "idle";
  }
}

const char *app_proto_bt_conn_to_str(app_bt_conn_state_t state) {
  switch (state) {
  case APP_BT_CONNECTING:
    return "connecting";
  case APP_BT_CONNECTED:
    return "connected";
  case APP_BT_DISCONNECTING:
    return "disconnecting";
  case APP_BT_DISCONNECTED:
  default:
    return "disconnected";
  }
}

const char *app_proto_bt_play_state_to_str(app_bt_play_state_t state) {
  switch (state) {
  case APP_BT_PLAY_BUFFERING:
    return "buffering";
  case APP_BT_PLAY_RUNNING:
    return "running";
  case APP_BT_PLAY_PAUSED:
    return "paused";
  case APP_BT_PLAY_ERROR:
    return "error";
  case APP_BT_PLAY_IDLE:
  default:
    return "idle";
  }
}

/* ====================================================================
 * 3. Northbound parser: PC -> S3 (public API from app_proto.h)
 * ==================================================================== */

app_err_code_t app_proto_net_parse_cmd(const char *line, size_t len,
                                       app_cmd_t *out_cmd,
                                       uint32_t *out_req_id) {
  if (out_req_id) {
    *out_req_id = 0;
  }
  if (!line || !out_cmd || len == 0) {
    return APP_ERR_SYNTAX;
  }

  memset(out_cmd, 0, sizeof(*out_cmd));
  out_cmd->client_fd = -1;

  /* Extract correlation "id" first so ctrl_srv can reply on later errors. */
  uint32_t req_id = 0;
  bool id_found = false;
  app_err_code_t err =
      app_json_get_opt_u32(line, len, "id", &req_id, &id_found);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (id_found) {
    out_cmd->req_id = req_id;
    if (out_req_id) {
      *out_req_id = req_id;
    }
  }

  char cmd_str[32];
  err = app_json_get_req_str(line, len, "cmd", cmd_str, sizeof(cmd_str), false);
  if (err != APP_ERR_OK) {
    return err;
  }

  if (strcmp(cmd_str, "status") == 0) {
    out_cmd->id = APP_CMD_STATUS;
  } else if (strcmp(cmd_str, "diag") == 0) {
    out_cmd->id = APP_CMD_DIAG;
  } else if (strcmp(cmd_str, "src_none") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_NONE;
  } else if (strcmp(cmd_str, "src_server") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_SERVER;
  } else if (strcmp(cmd_str, "src_net_radio") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_NET_RADIO;
  } else if (strcmp(cmd_str, "src_bt") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_BT;
  } else if (strcmp(cmd_str, "server_cfg") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_SERVER_CFG;

    err = app_json_get_req_str(line, len, "host", out_cmd->args.server_cfg.host,
                               sizeof(out_cmd->args.server_cfg.host), false);
    if (err != APP_ERR_OK) {
      return err;
    }

    uint32_t port = 0;
    err = app_json_get_req_u32(line, len, "port", &port);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (port == 0U || port > 65535U) {
      return APP_ERR_RANGE;
    }
    out_cmd->args.server_cfg.port = (uint16_t)port;

    char codec_str[16];
    err = app_json_get_req_str(line, len, "codec", codec_str, sizeof(codec_str),
                               false);
    if (err != APP_ERR_OK) {
      return err;
    }
    err = parse_codec_str(codec_str, &out_cmd->args.server_cfg.codec);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (out_cmd->args.server_cfg.codec == APP_CODEC_NONE) {
      return APP_ERR_RANGE;
    }
    if (out_cmd->args.server_cfg.codec == APP_CODEC_PCM) {
      return APP_ERR_NOT_SUPPORTED; /* Raw PCM over TCP has no pcm_cfg */
    }
  } else if (strcmp(cmd_str, "net_radio_cfg") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_NET_RADIO_CFG;

    err =
        app_json_get_req_str(line, len, "url", out_cmd->args.net_radio_cfg.url,
                             sizeof(out_cmd->args.net_radio_cfg.url), false);
    if (err != APP_ERR_OK) {
      return err;
    }

    char codec_str[16];
    bool codec_found = false;
    err = app_json_get_opt_str(line, len, "codec", codec_str, sizeof(codec_str),
                               false, &codec_found);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (codec_found) {
      err = parse_codec_str(codec_str, &out_cmd->args.net_radio_cfg.codec);
      if (err != APP_ERR_OK) {
        return err;
      }
      if (out_cmd->args.net_radio_cfg.codec == APP_CODEC_PCM) {
        return APP_ERR_NOT_SUPPORTED;
      }
    } else {
      out_cmd->args.net_radio_cfg.codec = APP_CODEC_NONE;
    }
  } else if (strcmp(cmd_str, "bt_cfg") == 0) {
    out_cmd->id = APP_CMD_SET_SRC_BT_CFG;

    uint32_t rate = 0;
    bool found = false;
    err = app_json_get_opt_u32(line, len, "rate", &rate, &found);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (found) {
      if (rate > APP_PROTO_MAX_RATE) {
        return APP_ERR_RANGE;
      }
      out_cmd->args.bt_cfg.fmt.sample_rate = rate;
    }

    uint32_t ch = 0;
    err = app_json_get_opt_u32(line, len, "ch", &ch, &found);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (found) {
      if (ch > APP_PROTO_MAX_CHANNELS) {
        return APP_ERR_RANGE;
      }
      out_cmd->args.bt_cfg.fmt.channels = (uint8_t)ch;
    }

    uint32_t bits = 0;
    err = app_json_get_opt_u32(line, len, "bits", &bits, &found);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (found) {
      if (bits > APP_PROTO_MAX_BITS) {
        return APP_ERR_RANGE;
      }
      out_cmd->args.bt_cfg.fmt.bits = (uint8_t)bits;
    }
  } else if (strcmp(cmd_str, "stop") == 0) {
    out_cmd->id = APP_CMD_STOP;
  } else if (strcmp(cmd_str, "pause") == 0) {
    out_cmd->id = APP_CMD_PAUSE;
  } else if (strcmp(cmd_str, "resume") == 0) {
    out_cmd->id = APP_CMD_RESUME;
  } else if (strcmp(cmd_str, "set_vol") == 0) {
    out_cmd->id = APP_CMD_SET_VOLUME;

    uint32_t vol = 0;
    err = app_json_get_req_u32(line, len, "vol", &vol);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (vol > 100U) {
      return APP_ERR_RANGE;
    }
    out_cmd->args.audio.vol = (uint8_t)vol;
  } else if (strcmp(cmd_str, "set_meta") == 0) {
    out_cmd->id = APP_CMD_SET_META;

    bool found = false;
    err = app_json_get_opt_str(line, len, "title", out_cmd->args.meta.title,
                               sizeof(out_cmd->args.meta.title), true, &found);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (found) {
      out_cmd->args.meta.mask |= APP_META_TITLE_SET;
    }

    err = app_json_get_opt_str(line, len, "artist", out_cmd->args.meta.artist,
                               sizeof(out_cmd->args.meta.artist), true, &found);
    if (err != APP_ERR_OK) {
      return err;
    }
    if (found) {
      out_cmd->args.meta.mask |= APP_META_ARTIST_SET;
    }

    if (out_cmd->args.meta.mask == 0U) {
      return APP_ERR_MISSING_FIELD; /* At least one of title/artist required */
    }
  } else {
    return APP_ERR_UNKNOWN_CMD;
  }

  return APP_ERR_OK;
}

/* ====================================================================
 * 4. Northbound serializers: S3 -> PC
 * ==================================================================== */

int app_proto_net_ser_err(char *buf, size_t cap, uint32_t req_id,
                          app_err_code_t code, const char *detail) {
  app_json_writer_t w;
  app_json_writer_init(&w, buf, cap);

  (void)app_json_write_fmt(&w,
                           "{\"id\":%lu,\"status\":\"err\",\"code\":%d,"
                           "\"msg\":\"%s\"",
                           (unsigned long)req_id, (int)code,
                           app_proto_err_to_str(code));
  if (detail && detail[0] != '\0') {
    (void)app_json_write_fmt(&w, ",\"detail\":");
    (void)app_json_write_str(&w, detail, APP_PROTO_ERR_DETAIL_MAX_LEN);
  }
  (void)app_json_write_fmt(&w, "}\n");
  return app_json_writer_finish(&w);
}

int app_proto_net_ser_ok(char *buf, size_t cap, uint32_t req_id) {
  app_json_writer_t w;
  app_json_writer_init(&w, buf, cap);

  (void)app_json_write_fmt(&w, "{\"id\":%lu,\"status\":\"ok\"}\n",
                           (unsigned long)req_id);
  return app_json_writer_finish(&w);
}

int app_proto_net_ser_evt(char *buf, size_t cap, const app_evt_t *evt,
                          uint32_t ts_ms) {
  if (!evt) {
    return -(int)APP_ERR_SYNTAX;
  }

  app_json_writer_t w;
  app_json_writer_init(&w, buf, cap);
  unsigned long ts = (unsigned long)ts_ms;

  switch (evt->id) {
  case APP_EVT_AUDIO_SRC_CHANGED:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"audio_src\",\"ts\":%lu,"
                             "\"src\":\"%s\"}\n",
                             ts, app_proto_src_to_str(evt->args.audio_src));
    break;
  case APP_EVT_AUDIO_STATE_CHANGED:
    (void)app_json_write_fmt(
        &w, "{\"evt\":\"audio_state\",\"ts\":%lu,\"state\":\"%s\"}\n", ts,
        app_proto_play_state_to_str(evt->args.audio_state));
    break;
  case APP_EVT_AUDIO_FORMAT_CHANGED:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"audio_fmt\",\"ts\":%lu,"
                             "\"rate\":%lu,\"ch\":%u,\"bits\":%u}\n",
                             ts, (unsigned long)evt->args.audio_fmt.sample_rate,
                             (unsigned int)evt->args.audio_fmt.channels,
                             (unsigned int)evt->args.audio_fmt.bits);
    break;
  case APP_EVT_AUDIO_VOLUME_CHANGED:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"audio_vol\",\"ts\":%lu,\"vol\":%u}\n",
                             ts, (unsigned int)evt->args.audio.vol_per);
    break;
  case APP_EVT_AUDIO_META_CHANGED:
    (void)app_json_write_fmt(&w, "{\"evt\":\"audio_meta\",\"ts\":%lu", ts);
    write_meta_event_fields(&w, &evt->args.meta);
    (void)app_json_write_fmt(&w, "}\n");
    break;
  case APP_EVT_AUDIO_EOS:
    (void)app_json_write_fmt(&w, "{\"evt\":\"audio_eos\",\"ts\":%lu}\n", ts);
    break;
  case APP_EVT_AUDIO_ERROR:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"audio_error\",\"ts\":%lu,"
                             "\"code\":%d,\"msg\":\"%s\",\"subcode\":%ld}\n",
                             ts, (int)evt->args.audio_err.code,
                             app_proto_err_to_str(evt->args.audio_err.code),
                             (long)evt->args.audio_err.subcode);
    break;
  case APP_EVT_BT_CONN_CHANGED:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"bt_conn\",\"ts\":%lu,"
                             "\"state\":\"%s\"}\n",
                             ts, app_proto_bt_conn_to_str(evt->args.bt_state));
    break;
  case APP_EVT_BT_AUDIO_STATE_CHANGED:
    (void)app_json_write_fmt(
        &w, "{\"evt\":\"bt_audio_state\",\"ts\":%lu,\"state\":\"%s\"}\n", ts,
        app_proto_bt_play_state_to_str(evt->args.bt_audio_state));
    break;
  case APP_EVT_BT_AUDIO_VOLUME_CHANGED:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"bt_audio_vol\",\"ts\":%lu,"
                             "\"vol_per\":%u,\"vol_abs\":%u}\n",
                             ts, (unsigned int)evt->args.bt_vol.vol_per,
                             (unsigned int)evt->args.bt_vol.vol_abs);
    break;
  case APP_EVT_BT_AUDIO_FORMAT_CHANGED:
    (void)app_json_write_fmt(&w,
                             "{\"evt\":\"bt_audio_fmt\",\"ts\":%lu,"
                             "\"rate\":%lu,\"ch\":%u,\"bits\":%u}\n",
                             ts, (unsigned long)evt->args.audio_fmt.sample_rate,
                             (unsigned int)evt->args.audio_fmt.channels,
                             (unsigned int)evt->args.audio_fmt.bits);
    break;
  case APP_EVT_BT_AUDIO_META_CHANGED:
    (void)app_json_write_fmt(&w, "{\"evt\":\"bt_audio_meta\",\"ts\":%lu", ts);
    write_meta_event_fields(&w, &evt->args.meta);
    (void)app_json_write_fmt(&w, "}\n");
    break;
  case APP_EVT_NONE:
  case APP_EVT_NET_UP:
  case APP_EVT_NET_DOWN:
  case APP_EVT_CTRL_CLIENT_ADD:
  case APP_EVT_CTRL_CLIENT_DEL:
  default:
    return -(int)APP_ERR_NOT_SUPPORTED;
  }

  return app_json_writer_finish(&w);
}

int app_proto_net_ser_status(char *buf, size_t cap, uint32_t req_id,
                             const app_status_t *st) {
  if (!st) {
    return -(int)APP_ERR_SYNTAX;
  }

  app_json_writer_t w;
  app_json_writer_init(&w, buf, cap);

  (void)app_json_write_fmt(&w,
                           "{\"id\":%lu,\"status\":\"ok\",\"data\":{"
                           "\"net_up\":%s,"
                           "\"active_src\":\"%s\","
                           "\"play_state\":\"%s\","
                           "\"vol\":%u,"
                           "\"fmt\":",
                           (unsigned long)req_id, st->net_up ? "true" : "false",
                           app_proto_src_to_str(st->active_src),
                           app_proto_play_state_to_str(st->play_state),
                           (unsigned int)st->master_vol);
  write_fmt_obj(&w, &st->active_fmt);

  (void)app_json_write_fmt(&w, ",\"meta\":");
  write_meta_full_obj(&w, &st->active_meta);

  (void)app_json_write_fmt(&w, ",\"server\":{\"configured\":%s,\"host\":",
                           st->server.configured ? "true" : "false");
  (void)app_json_write_str(&w, st->server.host, sizeof(st->server.host));
  (void)app_json_write_fmt(&w, ",\"port\":%u,\"codec\":\"%s\"}",
                           (unsigned int)st->server.port,
                           app_proto_codec_to_str(st->server.codec));

  (void)app_json_write_fmt(&w, ",\"radio\":{\"configured\":%s,\"url\":",
                           st->radio.configured ? "true" : "false");
  (void)app_json_write_str(&w, st->radio.url, sizeof(st->radio.url));
  (void)app_json_write_fmt(&w, ",\"codec\":\"%s\"}",
                           app_proto_codec_to_str(st->radio.codec));

  (void)app_json_write_fmt(&w,
                           ",\"bt\":{\"conn\":\"%s\",\"audio_state\":\"%s\","
                           "\"vol_per\":%u,\"vol_abs\":%u,\"fmt\":",
                           app_proto_bt_conn_to_str(st->bt.conn_state),
                           app_proto_bt_play_state_to_str(st->bt.audio_state),
                           (unsigned int)st->bt.vol_per,
                           (unsigned int)st->bt.vol_abs);
  write_fmt_obj(&w, &st->bt.fmt);

  (void)app_json_write_fmt(&w, ",\"meta\":");
  write_meta_full_obj(&w, &st->bt.meta);

  (void)app_json_write_fmt(&w, "}}}\n");
  return app_json_writer_finish(&w);
}

int app_proto_net_ser_diag(char *buf, size_t cap, uint32_t req_id,
                           const app_diag_t *diag, uint32_t uptime_s) {
  if (!diag) {
    return -(int)APP_ERR_SYNTAX;
  }

  unsigned long dropped_cmd = (unsigned long)atomic_load_explicit(
      &diag->dropped_cmd, memory_order_relaxed);
  unsigned long dropped_evt = (unsigned long)atomic_load_explicit(
      &diag->dropped_evt, memory_order_relaxed);

  app_json_writer_t w;
  app_json_writer_init(&w, buf, cap);

  (void)app_json_write_fmt(
      &w,
      "{\"id\":%lu,\"status\":\"ok\",\"data\":{"
      "\"uptime_s\":%lu,"
      "\"cmd_cnt\":%lu,"
      "\"evt_cnt\":%lu,"
      "\"err_cnt\":%lu,"
      "\"dropped_cmd\":%lu,"
      "\"dropped_evt\":%lu,"
      "\"bt_err_cnt\":%lu,"
      "\"uart_tx_err\":%lu,"
      "\"pipe_err_cnt\":%lu}}\n",
      (unsigned long)req_id, (unsigned long)uptime_s,
      (unsigned long)diag->cmd_cnt, (unsigned long)diag->evt_cnt,
      (unsigned long)diag->err_cnt, dropped_cmd, dropped_evt,
      (unsigned long)diag->bt_err_cnt, (unsigned long)diag->uart_tx_err,
      (unsigned long)diag->pipe_err_cnt);
  return app_json_writer_finish(&w);
}
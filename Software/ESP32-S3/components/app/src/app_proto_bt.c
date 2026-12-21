/**
 * @file app_proto_bt.c
 * @brief Southbound JSON protocol (S3 <-> WROOM BT slave over UART).
 *
 * @note Mode C (fire-and-forget): WROOM emits events and may reply with
 *       "status":"ok"/"err" ACKs, which are validated and ignored
 *       (APP_PROTO_BT_RX_IGNORED) because app_evt.h has no APP_EVT_BT_CMD_RESP.
 *       ctrl_uart must NEVER reply with errors to WROOM (prevents echo loops).
 */

#include "app_json.h"
#include "app_priv.h"
#include "app_proto.h"

#include <string.h>

/* ====================================================================
 * 1. Internal helpers
 * ==================================================================== */

static app_err_code_t parse_bt_conn_str(const char *s,
                                        app_bt_conn_state_t *out) {
  if (strcmp(s, "disconnected") == 0) {
    *out = APP_BT_DISCONNECTED;
  } else if (strcmp(s, "connecting") == 0) {
    *out = APP_BT_CONNECTING;
  } else if (strcmp(s, "connected") == 0) {
    *out = APP_BT_CONNECTED;
  } else if (strcmp(s, "disconnecting") == 0) {
    *out = APP_BT_DISCONNECTING;
  } else {
    return APP_ERR_RANGE;
  }
  return APP_ERR_OK;
}

static app_err_code_t parse_bt_play_state_str(const char *s,
                                              app_bt_play_state_t *out) {
  if (strcmp(s, "idle") == 0) {
    *out = APP_BT_PLAY_IDLE;
  } else if (strcmp(s, "buffering") == 0) {
    *out = APP_BT_PLAY_BUFFERING;
  } else if (strcmp(s, "running") == 0) {
    *out = APP_BT_PLAY_RUNNING;
  } else if (strcmp(s, "paused") == 0) {
    *out = APP_BT_PLAY_PAUSED;
  } else if (strcmp(s, "error") == 0) {
    *out = APP_BT_PLAY_ERROR;
  } else {
    return APP_ERR_RANGE;
  }
  return APP_ERR_OK;
}

static app_err_code_t parse_bt_vol_evt(const char *line, size_t len,
                                       app_evt_t *out_evt) {
  uint32_t vol_per = 0;
  uint32_t vol_abs = 0;
  bool has_per = false;
  bool has_abs = false;

  app_err_code_t err =
      app_json_get_opt_u32(line, len, "vol_per", &vol_per, &has_per);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (has_per && vol_per > 100U) {
    return APP_ERR_RANGE;
  }

  err = app_json_get_opt_u32(line, len, "vol_abs", &vol_abs, &has_abs);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (has_abs && vol_abs > 127U) {
    return APP_ERR_RANGE;
  }

  if (!has_per && !has_abs) {
    return APP_ERR_MISSING_FIELD;
  }

  /* Derive the missing scale so both fields stay coherent in app_status_t. */
  if (!has_per) {
    vol_per = (vol_abs * 100U + 63U) / 127U;
  } else if (!has_abs) {
    vol_abs = (vol_per * 127U + 50U) / 100U;
  }

  out_evt->id = APP_EVT_BT_AUDIO_VOLUME_CHANGED;
  out_evt->args.bt_vol.vol_per = (uint8_t)vol_per;
  out_evt->args.bt_vol.vol_abs = (uint8_t)vol_abs;
  return APP_ERR_OK;
}

static app_err_code_t parse_bt_fmt_evt(const char *line, size_t len,
                                       app_evt_t *out_evt) {
  uint32_t rate = 0;
  uint32_t ch = 0;
  uint32_t bits = 0;
  bool has_rate = false;
  bool has_ch = false;
  bool has_bits = false;

  app_err_code_t err = app_json_get_opt_u32(line, len, "rate", &rate, &has_rate);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (has_rate && rate > APP_PROTO_MAX_RATE) {
    return APP_ERR_RANGE;
  }

  err = app_json_get_opt_u32(line, len, "ch", &ch, &has_ch);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (has_ch && ch > APP_PROTO_MAX_CHANNELS) {
    return APP_ERR_RANGE;
  }

  err = app_json_get_opt_u32(line, len, "bits", &bits, &has_bits);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (has_bits && bits > APP_PROTO_MAX_BITS) {
    return APP_ERR_RANGE;
  }

  if (!has_rate && !has_ch && !has_bits) {
    return APP_ERR_MISSING_FIELD;
  }

  out_evt->id = APP_EVT_BT_AUDIO_FORMAT_CHANGED;
  out_evt->args.audio_fmt.sample_rate = rate;
  out_evt->args.audio_fmt.channels = (uint8_t)ch;
  out_evt->args.audio_fmt.bits = (uint8_t)bits;
  return APP_ERR_OK;
}

static app_err_code_t parse_bt_meta_evt(const char *line, size_t len,
                                        app_evt_t *out_evt) {
  uint32_t mask = 0;
  bool mask_found = false;
  bool title_found = false;
  bool artist_found = false;

  app_err_code_t err =
      app_json_get_opt_u32(line, len, "mask", &mask, &mask_found);
  if (err != APP_ERR_OK) {
    return err;
  }
  if (mask_found && mask > 255U) {
    return APP_ERR_RANGE;
  }

  err = app_json_get_opt_str(line, len, "title", out_evt->args.meta.title,
                             sizeof(out_evt->args.meta.title), true,
                             &title_found);
  if (err != APP_ERR_OK) {
    return err;
  }

  err = app_json_get_opt_str(line, len, "artist", out_evt->args.meta.artist,
                             sizeof(out_evt->args.meta.artist), true,
                             &artist_found);
  if (err != APP_ERR_OK) {
    return err;
  }

  if (mask_found) {
    out_evt->args.meta.mask = (uint8_t)mask;
  } else {
    uint8_t derived = 0;
    if (title_found) {
      derived |= APP_META_TITLE_SET;
    }
    if (artist_found) {
      derived |= APP_META_ARTIST_SET;
    }
    out_evt->args.meta.mask = derived;
  }

  out_evt->id = APP_EVT_BT_AUDIO_META_CHANGED;
  return APP_ERR_OK;
}

/* ====================================================================
 * 2. Southbound parser: WROOM -> S3 (public API from app_proto.h)
 * ==================================================================== */

app_err_code_t app_proto_bt_parse_rx(const char *line, size_t len,
                                     app_proto_bt_rx_type_t *out_type,
                                     app_evt_t *out_evt) {
  if (out_type) {
    *out_type = APP_PROTO_BT_RX_UNKNOWN;
  }
  if (!line || !out_type || !out_evt || len == 0) {
    return APP_ERR_SYNTAX;
  }

  memset(out_evt, 0, sizeof(*out_evt));

  /* 1. Asynchronous event emitted by WROOM ("evt") */
  char evt_str[32];
  bool evt_found = false;
  app_err_code_t err = app_json_get_opt_str(line, len, "evt", evt_str,
                                            sizeof(evt_str), false, &evt_found);
  if (err != APP_ERR_OK) {
    return err;
  }

  if (evt_found) {
    if (strcmp(evt_str, "bt_conn") == 0) {
      char state_str[24];
      err = app_json_get_req_str(line, len, "state", state_str,
                                 sizeof(state_str), false);
      if (err != APP_ERR_OK) {
        return err;
      }
      err = parse_bt_conn_str(state_str, &out_evt->args.bt_state);
      if (err != APP_ERR_OK) {
        return err;
      }
      out_evt->id = APP_EVT_BT_CONN_CHANGED;
      *out_type = APP_PROTO_BT_RX_EVT;
      return APP_ERR_OK;
    }

    if (strcmp(evt_str, "bt_audio_state") == 0) {
      char state_str[24];
      err = app_json_get_req_str(line, len, "state", state_str,
                                 sizeof(state_str), false);
      if (err != APP_ERR_OK) {
        return err;
      }
      err = parse_bt_play_state_str(state_str, &out_evt->args.bt_audio_state);
      if (err != APP_ERR_OK) {
        return err;
      }
      out_evt->id = APP_EVT_BT_AUDIO_STATE_CHANGED;
      *out_type = APP_PROTO_BT_RX_EVT;
      return APP_ERR_OK;
    }

    if (strcmp(evt_str, "bt_audio_vol") == 0) {
      err = parse_bt_vol_evt(line, len, out_evt);
      if (err == APP_ERR_OK) {
        *out_type = APP_PROTO_BT_RX_EVT;
      }
      return err;
    }

    if (strcmp(evt_str, "bt_audio_fmt") == 0) {
      err = parse_bt_fmt_evt(line, len, out_evt);
      if (err == APP_ERR_OK) {
        *out_type = APP_PROTO_BT_RX_EVT;
      }
      return err;
    }

    if (strcmp(evt_str, "bt_audio_meta") == 0) {
      err = parse_bt_meta_evt(line, len, out_evt);
      if (err == APP_ERR_OK) {
        *out_type = APP_PROTO_BT_RX_EVT;
      }
      return err;
    }

    if (strcmp(evt_str, "pipe_state") == 0 ||
        strcmp(evt_str, "pipe_fmt") == 0 || strcmp(evt_str, "pipe_err") == 0) {
      *out_type = APP_PROTO_BT_RX_IGNORED;
      return APP_ERR_OK;
    }

    return APP_ERR_UNKNOWN_CMD;
  }

  /* 2. ACK / ERR response from WROOM ("status") — ignored in mode C */
  char status_str[16];
  bool status_found = false;
  err = app_json_get_opt_str(line, len, "status", status_str,
                             sizeof(status_str), false, &status_found);
  if (err != APP_ERR_OK) {
    return err;
  }

  if (status_found) {
    if (strcmp(status_str, "ok") == 0 || strcmp(status_str, "err") == 0) {
      *out_type = APP_PROTO_BT_RX_IGNORED;
      return APP_ERR_OK;
    }
    return APP_ERR_SYNTAX;
  }

  /* Reject anything else (including unexpected "cmd" frames from WROOM). */
  return APP_ERR_MISSING_FIELD;
}

/* ====================================================================
 * 3. Southbound serializer: S3 -> WROOM (private API from app_priv.h)
 * ==================================================================== */

int app_proto_bt_ser_cmd(char *buf, size_t cap, uint32_t req_id,
                         const app_bt_cmd_t *cmd) {
  if (!cmd) {
    return -(int)APP_ERR_SYNTAX;
  }

  app_json_writer_t w;
  app_json_writer_init(&w, buf, cap);
  unsigned long id = (unsigned long)req_id;

  switch (cmd->id) {
  case APP_BT_CMD_START:
    (void)app_json_write_fmt(&w, "{\"id\":%lu,\"cmd\":\"bt_start\"}\n", id);
    break;
  case APP_BT_CMD_STOP:
    (void)app_json_write_fmt(&w, "{\"id\":%lu,\"cmd\":\"bt_stop\"}\n", id);
    break;
  case APP_BT_CMD_AUDIO_PLAY:
    (void)app_json_write_fmt(&w, "{\"id\":%lu,\"cmd\":\"play\"}\n", id);
    break;
  case APP_BT_CMD_AUDIO_PAUSE:
    (void)app_json_write_fmt(&w, "{\"id\":%lu,\"cmd\":\"pause\"}\n", id);
    break;
  case APP_BT_CMD_AUDIO_STOP:
    (void)app_json_write_fmt(&w, "{\"id\":%lu,\"cmd\":\"stop\"}\n", id);
    break;
  case APP_BT_CMD_SET_VOLUME:
    if (cmd->vol_per > 100U) {
      return -(int)APP_ERR_RANGE;
    }
    (void)app_json_write_fmt(&w,
                             "{\"id\":%lu,\"cmd\":\"set_vol\",\"val\":%u}\n",
                             id, (unsigned int)cmd->vol_per);
    break;
  case APP_BT_CMD_SYNC:
    (void)app_json_write_fmt(&w, "{\"id\":%lu,\"cmd\":\"bt_sync\"}\n", id);
    break;
  case APP_BT_CMD_NONE:
  default:
    return -(int)APP_ERR_UNKNOWN_CMD;
  }

  return app_json_writer_finish(&w);
}
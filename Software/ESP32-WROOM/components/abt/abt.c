/**
 * @file abt.c
 */
#include "abt.h"
#include "abt_config.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/*
 * @brief We need glogal (static) instance of abt_t, because esp_bt callbacks do
 * not have *arg parameter.
 */
static abt_t s_bt = NULL;

struct abt_s {
  abt_cfg_t cfg;
  abt_diag_t diag;
  abt_metadata_t meta;
  abt_audio_t audio;

  _Atomic abt_gap_state_t gap_state;
  _Atomic abt_a2dp_state_t a2dp_state;
  _Atomic abt_a2dp_audio_state_t a2dp_audio_state;
  _Atomic bool started;
};

_Static_assert(sizeof(struct abt_s) <= ABT_STORAGE_SIZE,
               "size of abt_s exceeds ABT_STORAGE_SIZE");

/* Helper functions */

static void set_gap_state(abt_t bt, abt_gap_state_t new) {
  abt_gap_state_t old = atomic_exchange(&bt->gap_state, new);
  if (old != new) {
    ABT_LOGI("gap state: %d -> %d", old, new);
  }
}

static void set_a2dp_state(abt_t bt, abt_a2dp_state_t new) {
  abt_a2dp_state_t old = atomic_exchange(&bt->a2dp_state, new);
  if (old != new) {
    ABT_LOGI("a2dp state: %d -> %d", old, new);
  }
}

static void set_a2dp_audio_state(abt_t bt, abt_a2dp_audio_state_t new) {
  abt_a2dp_audio_state_t old = atomic_exchange(&bt->a2dp_audio_state, new);
  if (old != new) {
    ABT_LOGI("a2dp audio state: %d -> %d", old, new);
  }
}

/* BLUETOOTH CALLBACKS */

static void on_gap_event_cb(esp_bt_gap_cb_event_t gap_event,
                            esp_bt_gap_cb_param_t *param) {
  if (!s_bt) {
    return;
  }

  switch (gap_event) {
  case ESP_BT_GAP_KEY_NOTIF_EVT:
    break;

  case ESP_BT_GAP_AUTH_CMPL_EVT:
    break;

  case ESP_BT_GAP_MODE_CHG_EVT:
    break;

  case ESP_BT_GAP_PIN_REQ_EVT:
    break;

  default:
    return;
  }
}

static void on_a2d_event_cb(esp_a2d_cb_event_t a2d_event,
                            esp_a2d_cb_param_t *param) {
  if (!s_bt) {
    return;
  }

  switch (a2d_event) {
  case ESP_A2D_CONNECTION_STATE_EVT: {
    switch (param->conn_stat.state) {
    case ESP_A2D_CONNECTION_STATE_CONNECTING:
      break;

    case ESP_A2D_CONNECTION_STATE_CONNECTED:
      break;

    case ESP_A2D_CONNECTION_STATE_DISCONNECTING:
      break;

    case ESP_A2D_CONNECTION_STATE_DISCONNECTED:
      break;
    }
    break;
  }
  case ESP_A2D_AUDIO_CFG_EVT:
    // what config ???
    break;

  case ESP_A2D_AUDIO_STATE_EVT:
    break;

  default:
    break;
  }
}

static void on_avrc_ct_event_cb(esp_avrc_ct_cb_event_t avrc_ct_event,
                                esp_avrc_ct_cb_param_t *param) {
  if (!s_bt) {
    return;
  }

  switch (avrc_ct_event) {
  case ESP_AVRC_CT_CONNECTION_STATE_EVT:
    break;

  case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
    break;

  case ESP_AVRC_CT_METADATA_RSP_EVT:
    break;

  default:
    return;
  }
}

static void on_avrc_tg_event_cb(esp_avrc_tg_cb_event_t avrc_tg_event,
                                esp_avrc_tg_cb_param_t *param) {
  if (!s_bt) {
    return;
  }
  switch (avrc_tg_event) {

  case ESP_AVRC_TG_CONNECTION_STATE_EVT:
    break;

  case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
    break;

  case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
    break;

  default:
    return;
  }
}

static void on_a2dp_data_cb(const uint8_t *data, uint32_t len) {
  if (s_bt && s_bt->cfg.on_data) {
    s_bt->cfg.on_data(s_bt->cfg.data_ctx, data, len);
  }
}

/* API */
abt_err_t abt_init(abt_handle_storage_t *storage, const abt_cfg_t *cfg,
                   abt_t *out) {
  if (!storage || !cfg || !out) {
    return ABT_ERR_INVALID_ARG;
  }
  if (cfg->name[0] == '\0') {
    return ABT_ERR_INVALID_ARG;
  }
  size_t name_len = strnlen(cfg->name, sizeof(cfg->name));
  if (name_len == 0 || name_len > ABT_DEVICE_NAME_MAX_LEN) {
    return ABT_ERR_INVALID_ARG;
  }

  memset(storage, 0, sizeof(*storage));
  abt_t bt = (abt_t)storage;
  bt->cfg = *cfg;
  memset(&bt->diag, 0, sizeof(bt->diag));
  memset(&bt->meta, 0, sizeof(bt->meta));
  memset(&bt->audio, 0, sizeof(bt->audio));
  bt->gap_state = ABT_GAP_STATE_GENERAL_DISCOVERABLE;
  bt->a2dp_state = ABT_A2DP_STATE_DISCONNECTED;
  bt->a2dp_audio_state = ABT_A2DP_AUDIO_STATE_IDLE;

  s_bt = bt;
  *out = bt;
  return ABT_OK;
}

abt_err_t abt_destroy(abt_t bt) {
  if (!bt) {
    return ABT_ERR_INVALID_ARG;
  }
  if (atomic_load(&bt->started)) {
    abt_stop(bt);
  }
  memset(bt, 0, sizeof(struct abt_s));
  if (s_bt == bt) {
    s_bt = NULL;
  }
  return ABT_OK;
}

abt_err_t abt_start(abt_t bt) {

  if (!bt) {
    return ABT_ERR_INVALID_ARG;
  }

  // TODO: some things can be initialized once in the code
  ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

  esp_bt_controller_config_t bt_config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_bt_controller_init(&bt_config));
  ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

  esp_bluedroid_config_t bluedroid_config = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid_config));
  ESP_ERROR_CHECK(esp_bluedroid_enable());

  esp_err_t err = esp_bt_gap_set_device_name(bt->cfg.name);
  if (err != ESP_OK) {
    return ABT_ERR_FAIL;
  }

  ESP_ERROR_CHECK(esp_bt_gap_register_callback(on_gap_event_cb));

  esp_bt_cod_t cod = {0};
  cod.major = 0x04;
  cod.minor = 0x05;
  cod.service = 0x120;
  esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);

  ESP_ERROR_CHECK(esp_avrc_ct_init());
  ESP_ERROR_CHECK(esp_avrc_ct_register_callback(on_avrc_ct_event_cb));

  ESP_ERROR_CHECK(esp_avrc_tg_init());
  ESP_ERROR_CHECK(esp_avrc_tg_register_callback(on_avrc_tg_event_cb));

  esp_avrc_psth_bit_mask_t allowed_mask = {0};
  esp_avrc_tg_get_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_ALLOWED_CMD,
                                  &allowed_mask);
  esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD,
                                  &allowed_mask);

  esp_avrc_rn_evt_cap_mask_t evt_cap_mask = {0};
  esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_cap_mask,
                                     ESP_AVRC_RN_VOLUME_CHANGE);
  esp_avrc_tg_set_rn_evt_cap(&evt_cap_mask);

  ESP_ERROR_CHECK(esp_a2d_sink_init());
  ESP_ERROR_CHECK(esp_a2d_register_callback(on_a2d_event_cb));
  ESP_ERROR_CHECK(esp_a2d_sink_register_data_callback(on_a2dp_data_cb));

  esp_bt_io_cap_t io_cap = ESP_BT_IO_CAP_NONE;
  ESP_ERROR_CHECK(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &io_cap,
                                                sizeof(io_cap)));

  ESP_ERROR_CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE,
                                           ESP_BT_GENERAL_DISCOVERABLE));

  atomic_store(&bt->started, true);
  return ABT_OK;
}

abt_err_t abt_stop(abt_t bt) {
  if (!bt) {
    return ABT_ERR_INVALID_ARG;
  }
  // TODO: stop bt
  atomic_store(&bt->started, false);
  return ABT_OK;
}

abt_err_t abt_get_diag(abt_t bt, abt_diag_t *out) {
  if (!bt || !out) {
    return ABT_ERR_INVALID_ARG;
  }
  *out = bt->diag;
  return ABT_OK;
}

abt_err_t abt_reset_diag(abt_t bt) {
  if (!bt) {
    return ABT_ERR_INVALID_ARG;
  }
  memset(&bt->diag, 0, sizeof(bt->diag));
  return ABT_OK;
}

abt_err_t abt_get_metadata(abt_t bt, abt_metadata_t *out) {
  if (!bt || !out) {
    return ABT_ERR_INVALID_ARG;
  }
  *out = bt->meta;
  return ABT_OK;
}
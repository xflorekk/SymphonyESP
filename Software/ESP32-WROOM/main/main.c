#include "abt.h"
#include "abt_config.h" // dla ABT_LOGI
#include "freertos/projdefs.h"
#include <nvs_flash.h>

static abt_handle_storage_t abt_storage;
static abt_t abt;

void on_bt_event_cb(void *ctx, const abt_event_t *evt) {
  if (!evt) {
    return;
  }

  switch (evt->evt_id) {
  case ABT_EVENT_BT_CONNECTING:
    ABT_LOGI("EVT: BT connecting...");
    break;

  case ABT_EVENT_BT_CONNECTED:
    ABT_LOGI("EVT: BT connected");
    break;

  case ABT_EVENT_BT_DISCONNECTING:
    ABT_LOGI("EVT: BT disconnecting...");
    break;

  case ABT_EVENT_BT_DISCONNECTED:
    ABT_LOGI("EVT: BT disconnected");
    break;

  case ABT_EVENT_AUDIO_METADATA_CHANGED:
    // event niesie częściowe metadane (tylko tytuł albo tylko artysta),
    // więc logujemy to, co niepuste.
    if (evt->args.meta.title[0] != '\0') {
      ABT_LOGI("EVT: metadata title = \"%s\"", evt->args.meta.title);
    }
    if (evt->args.meta.artist[0] != '\0') {
      ABT_LOGI("EVT: metadata artist = \"%s\"", evt->args.meta.artist);
    }
    break;

  case ABT_EVENT_AUDIO_FORMAT_CHANGED:
    ABT_LOGI("EVT: audio format changed: rate=%lu Hz, channels=%u, bits=%u",
             (unsigned long)evt->args.audio.sample_rate,
             evt->args.audio.channels, evt->args.audio.bits);
    break;

  case ABT_EVENT_AUDIO_TRACK_CHANGED:
    ABT_LOGI("EVT: track changed (waiting for metadata...)");
    break;

  case ABT_EVENT_AUDIO_VOLUME_CHANGED:
    ABT_LOGI("EVT: volume changed: %u/127 (%u%%)", evt->args.audio.volume,
             (unsigned)((evt->args.audio.volume * 100) / 127));
    break;

  case ABT_EVENT_AUDIO_STREAM_STARTED:
    ABT_LOGI("EVT: audio stream STARTED");
    break;

  case ABT_EVENT_AUDIO_STREAM_STOPPED:
    ABT_LOGI("EVT: audio stream STOPPED");
    break;

  default:
    ABT_LOGW("EVT: unknown event id=%d", (int)evt->evt_id);
    break;
  }
}

void on_a2dp_data_cb(void *ctx, const uint8_t *data, uint32_t len) {
  // Na razie tylko licznik, żeby nie spamować logów per ramka.
  // Jeśli chcesz zobaczyć ruch, odkomentuj poniższe (ale uwaga: to
  // callback z kontekstu stosu BT — logowanie tutaj jest wolne).

  static uint32_t frames = 0;
  if ((frames++ % 100) == 0) {
    ABT_LOGI("A2DP data: %lu B (frame #%lu)", (unsigned long)len,
             (unsigned long)frames);
  }

  if ((frames % 1000) == 0) {
    abt_avrc_ct_pause_cmd(abt);
    abt_avrc_ct_volume_cmd(abt, 13);
  }
  (void)ctx;
  (void)data;
}

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  abt_cfg_t abt_cfg = {
      .data_ctx = NULL,
      .event_ctx = NULL,
      .on_data = on_a2dp_data_cb,
      .on_event = on_bt_event_cb,
      .name = "SymphonyESP",
  };
  if (abt_init(&abt_storage, &abt_cfg, &abt) != ABT_OK) {
    ABT_LOGE("abt_init failed");
    return;
  }

  ABT_LOGI("abt initialized, starting...");
  if (abt_start(abt) != ABT_OK) {
    ABT_LOGE("abt_start failed");
    return;
  }
  ABT_LOGI("abt started, waiting for BT connection");
}
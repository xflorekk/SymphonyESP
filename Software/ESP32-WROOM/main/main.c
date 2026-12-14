#include "abt.h"
#include "abt_config.h" // dla ABT_LOGI
#include "app.h"
#include "app_config.h"
#include <nvs_flash.h>

static abt_handle_storage_t abt_storage;
static app_handle_storage_t app_storage;

static abt_t abt = NULL;
static app_t app = NULL;

void on_a2dp_data_cb(void *ctx, const uint8_t *data, uint32_t len) {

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
      .event_ctx = &app_storage,
      .on_data = on_a2dp_data_cb,
      .on_event = app_bt_on_evt_cb,
      .name = "SymphonyESP",
  };
  if (abt_init(&abt_storage, &abt_cfg, &abt) != ABT_OK) {
    ABT_LOGE("abt_init failed");
    return;
  }

  app_cfg_t app_cfg = {
      .abt = abt,
  };
  if (app_init(&app_storage, &app_cfg, &app) != APP_OK) {
    APP_LOGE("app_init failed");
    return;
  }

  if (app_start_system(app) != APP_OK) {
    APP_LOGE("app_start_system failed");
    return;
  }
}
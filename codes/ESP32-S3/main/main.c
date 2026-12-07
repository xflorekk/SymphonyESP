#include "app.h"
#include "ctrl_srv.h"
#include "wifi.h"
#include <esp_err.h>
#include <esp_log.h>
#include <nvs_flash.h>


static const char *TAG = "main";

static app_t app = NULL;
static wifi_t wifi = NULL;
static ctrl_srv_t ctrl_srv = NULL;

static app_handle_storage_t app_storage;
static wifi_handle_storage_t wifi_storage;
static ctrl_srv_handle_storage_t ctrl_srv_storage;

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  app_cfg_t app_cfg = {0};
  if (app_init(&app_storage, &app_cfg, &app) != APP_OK) {
    return;
  }

  wifi_cfg_t wifi_cfg = {
      .ssid = "UPC4608267",
      .password = "VaysfpjbkcA8",
      .on_event = app_wifi_on_evt_cb,
      .user_ctx = app,
      .auto_reconnect = true,
      .max_retry = 10,
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
  };
  if (wifi_init(&wifi_storage, &wifi_cfg, &wifi) != WIFI_OK) {
    return;
  }

  ctrl_srv_cfg_t ctrl_srv_cfg = {
      .port = 0,
      .user_ctx = app,
      .on_cmd = app_ctrl_srv_on_cmd_cb,
      .on_evt = app_ctrl_srv_on_evt_cb,
  };
  if (ctrl_srv_init(&ctrl_srv_storage, &ctrl_srv_cfg, &ctrl_srv) !=
      CTRL_SRV_OK) {
    return;
  }

  app_set_handles(app, wifi, ctrl_srv);

  if (app_start_system(app) != APP_OK) {
    ESP_LOGE(TAG, "couldn't start system...");
    return;
  }
}
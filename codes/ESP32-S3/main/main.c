#include "app.h"
#include "esp_err.h"
#include "wifi.h"
#include <nvs_flash.h>

static app_t app = NULL;
static wifi_t wifi = NULL;

static app_handle_storage_t app_storage;
static wifi_handle_storage_t wifi_storage;

void app_main(void) {
  ESP_ERROR_CHECK(nvs_flash_init());

  app_cfg_t app_cfg = {0};
  if (app_init(&app_storage, &app_cfg, &app) != APP_OK) {
    return;
  }

  wifi_cfg_t wifi_cfg = {
      .ssid = "fiberway.pl_6c",
      .password = "28567911",
      .on_event = app_handle_wifi_event,
      .user_ctx = app,
      .auto_reconnect = true,
      .max_retry = 10,
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
  };
  wifi_init(&wifi_storage, &wifi_cfg, &wifi);

  app_set_handles(app, wifi);
  app_start_system(app);
}
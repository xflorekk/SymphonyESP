#include "app.h"
#include "app_config.h"
#include "ctrl_srv.h"
#include "wifi.h"
#include <nvs_flash.h>

const char *TAG = "main";
static app_handle_storage_t app_storage;
static wifi_handle_storage_t wifi_storage;
static ctrl_srv_handle_storage_t ctrl_srv_storage;

void app_main(void) {
  ESP_ERROR_CHECK(nvs_flash_init());

  // 1. Inicjalizacja APP (bez uchwytów na razie)
  app_t app = NULL;
  app_cfg_t app_cfg = {.task_prio = 5, .task_core = 0};
  if (app_create(&app_storage, &app_cfg, &app) != APP_OK)
    return;

  // 2. Inicjalizacja WiFi (przekazujemy APP jako kontekst!)
  wifi_t wifi = NULL;
  wifi_cfg_t wifi_cfg = {
      .ssid = "SSID",
      .password = "PASS",
      .on_event = app_handle_wifi_event, // <-- FUNKCJA Z APP.C
      .user_ctx = app,                   // <-- Przekazujemy app_t
      .auto_reconnect = true,
      .max_retry = 10,
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
  };
  wifi_init(&wifi_storage, &wifi_cfg, &wifi);

  // 3. Inicjalizacja CtrlSrv (przekazujemy APP jako kontekst!)
  ctrl_srv_t ctrl_srv = NULL;
  ctrl_srv_cfg_t ctrl_srv_cfg = {
      .port = 9001,
      .max_clients = 5,
      .on_cmd = app_handle_srv_cmd, // <-- FUNKCJA Z APP.C
      .idle_timeout_ms = 60000,     //
      .user_ctx = app,              // <-- Przekazujemy app_t
  };
  ctrl_srv_init(&ctrl_srv_storage, &ctrl_srv_cfg, &ctrl_srv);

  // 4. Wstrzykujemy uchwyty do APP
  app_set_handles(app, wifi, ctrl_srv);

  // 5. Startujemy system
  app_start(app);
}
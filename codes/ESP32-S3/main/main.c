#include "app.h"
#include "app_config.h"
#include "ctrl_srv.h"
#include "pipeline.h"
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
      .ssid = "fiberway.pl_6c",
      .password = "28567911",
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

  pipeline_t pipe = NULL;
  pipeline_cfg_t pipe_cfg = {
      .event_cb = app_handle_pipe_event,
      .event_user_ctx = app,
      .i2s_cfg =
          {
              .audio_cfg =
                  {
                      .rate = 44100,
                      .bits = 16,
                      .frame_size = 4,
                      .mode = 2,
                  },
              .dma_cfg =
                  {
                      .auto_clear = true,
                      .dma_buf_count = 8,
                      .dma_buf_len = 1024,
                  },
              .gpio_cfg =
                  {
                      .mclk_gpio = 4,
                      .bclk_gpio = 5,
                      .dout_gpio = 6,
                      .ws_gpio = 7,
                  },
              .is_tx = true,
              .port = I2S_NUM_0,
              .role = I2S_ROLE_MASTER,
          },
      .cmp_buf_bytes = 1024000,
      .pcm_buf_bytes = 524288,
      .prebuffer_bytes = 192608,
  };
  if (pipeline_create(&pipe_cfg, &pipe) != PIPE_OK) {
    return;
  }

  // 5. Wstrzykujemy uchwyty do APP
  app_set_handles(app, wifi, ctrl_srv, pipe);

  // 5. Startujemy system
  app_start(app);
}
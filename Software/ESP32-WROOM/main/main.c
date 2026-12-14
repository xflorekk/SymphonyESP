#include "abt.h"
#include "abt_config.h" // dla ABT_LOGI
#include "abuf.h"
#include "ai2s.h"
#include "app.h"
#include "app_config.h"
#include "pipe.h"
#include <nvs_flash.h>

static abt_handle_storage_t abt_storage;
static app_handle_storage_t app_storage;
static pipe_handle_storage_t pipe_storage;

static abt_t abt = NULL;
static app_t app = NULL;
static pipe_t pipe = NULL;
static abuf_t buf_pcm = NULL;
static ai2s_t i2s_tx = NULL;

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  abuf_cfg_t abuf_cfg = {
      .mem = ABUF_MEM_INTERNAL,
      .capacity_bytes = (72 * 1024),
      .frame_size = 4U,
  };
  abuf_err_t abuferr = abuf_create(&abuf_cfg, &buf_pcm);
  if (abuferr != ABUF_OK) {
    APP_LOGE("abuf_create failed, err=%d", abuferr);
    return;
  }

  ai2s_cfg_t ai2s_cfg = {
      .port = I2S_NUM_0,
      .role = I2S_ROLE_MASTER,
      .is_tx = true,
      .audio_cfg =
          {
              .rate = 44100U,
              .bits = 16U,
              .mode = 2U,
              .frame_size = 4U,
          },
      .gpio_cfg =
          {
              .mclk_gpio = -1,
              .bclk_gpio = 21,
              .ws_gpio = 18,
              .dout_gpio = 19,
              .din_gpio = -1,
          },
      .dma_cfg =
          {
              .dma_buf_count = 8U,
              .dma_buf_len = 256U,
              .auto_clear = true,
          },
  };
  ai2s_err_t ai2serr = ai2s_create(&ai2s_cfg, &i2s_tx);
  if (ai2serr != AI2S_OK) {
    APP_LOGE("ai2s_create failed, err=%d", ai2serr);
    return;
  }

  pipe_cfg_t pipe_cfg = {
      .i2s_tx = i2s_tx,
      .buf_pcm = buf_pcm,
      .prebuf_bytes = (32 * 1024),
      .on_evt = app_pipe_on_evt_cb,
      .user_ctx = &app_storage,
  };
  pipe_err_t pipeerr = pipe_init(&pipe_storage, &pipe_cfg, &pipe);
  if (pipeerr != PIPE_OK) {
    APP_LOGE("pipe_init failed, err=%d", pipeerr);
    return;
  }

  abt_cfg_t abt_cfg = {
      .data_ctx = &pipe_storage,
      .event_ctx = &app_storage,
      .on_data = pipe_on_a2dp_data_cb,
      .on_event = app_bt_on_evt_cb,
      .name = "SymphonyESP",
  };
  if (abt_init(&abt_storage, &abt_cfg, &abt) != ABT_OK) {
    ABT_LOGE("abt_init failed");
    return;
  }

  app_cfg_t app_cfg = {
      .abt = abt,
      .pipe = pipe,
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
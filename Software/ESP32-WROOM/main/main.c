#include "abt.h"
#include "abt_config.h" // dla ABT_LOGI
#include "abuf.h"
#include "ai2s.h"
#include "app.h"
#include "app_config.h"
#include "ctrl_uart.h"
#include "pipe.h"
#include "uart.h"
#include <nvs_flash.h>

static abt_handle_storage_t abt_storage;
static app_handle_storage_t app_storage;
static pipe_handle_storage_t pipe_storage;
static uart_storage_handle_t uart_storage;
static ctrl_uart_storage_handle_t cuart_storage;

static abt_t abt = NULL;
static app_t app = NULL;
static pipe_t pipe = NULL;
static abuf_t buf_pcm = NULL;
static ai2s_t i2s_tx = NULL;
static uart_t uart = NULL;
static ctrl_uart_t ctrl_uart = NULL;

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

  uart_cfg_t uart_cfg = {
      .port = UART_NUM_1,
      .baud_rate = 115200,
      .cts_gpio = -1,
      .rts_gpio = -1,
      .rx_gpio = 16,
      .tx_gpio = 17,
      .data_bits = UART_DATA_8_BITS,
      .stop_bits = UART_STOP_BITS_1,
      .parity = UART_PARITY_DISABLE,
      .tx_buf_size = 2048,
      .rx_buf_size = 2048,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
  };
  uart_err_t uarterr = uart_init(&uart_storage, &uart_cfg, &uart);
  if (uarterr != UART_OK) {
    APP_LOGE("uart_init failed, err=%d", uarterr);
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
      .ctrl_uart =
          NULL, /* podpinamy dopiero po app_init(), żeby uniknąć wyścigu */
  };
  if (app_init(&app_storage, &app_cfg, &app) != APP_OK) {
    APP_LOGE("app_init failed");
    return;
  }

  ctrl_uart_cfg_t ctrl_uart_cfg = {
      .uart = uart,
      .on_cmd = app_ctrl_uart_on_cmd_cb,
      .user_ctx = app,
  };
  ctrl_uart_err_t cuarterr =
      ctrl_uart_init(&cuart_storage, &ctrl_uart_cfg, &ctrl_uart);
  if (cuarterr != CTRL_UART_OK) {
    APP_LOGE("ctrl_uart_init failed, err=%d", cuarterr);
    return;
  }

  app_set_ctrl_uart(app, ctrl_uart);

  if (app_start_system(app) != APP_OK) {
    APP_LOGE("app_start_system failed");
    return;
  }
}
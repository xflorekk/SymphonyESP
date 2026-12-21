/**
 * @file main.c
 * @brief ESP32-S3 composition root — clean per-subsystem init helpers with
 *        static module handles and internal-SRAM static storage.
 */

#include "abuf.h"
#include "adec.h"
#include "ai2s.h"
#include "app.h"
#include "asrc_radio.h"
#include "asrc_tcp.h"
#include "ctrl_srv.h"
#include "ctrl_uart.h"
#include "pipe.h"
#include "uart.h"
#include "wifi.h"

#include <driver/gpio.h>
#include <esp_err.h>
#include <esp_log.h>
#include <nvs_flash.h>

static const char *TAG = "main";

/* ====================================================================
 * 1. Board / subsystem constants
 * ==================================================================== */

#define I2S_TX_PORT I2S_NUM_0
#define I2S_TX_MCLK_PIN 7
#define I2S_TX_BCLK_PIN 4
#define I2S_TX_WS_PIN 6
#define I2S_TX_DOUT_PIN 5

#define UART_BT_PORT UART_NUM_1
#define UART_BT_BAUD 115200
#define UART_BT_RX_PIN 16
#define UART_BT_TX_PIN 17
#define UART_BT_BUF_SIZE 2048

#define PIPE_PREBUFFER_BYTES 8192U

#define WIFI_SSID "fiberway.pl_6c"
#define WIFI_PASS "28567911"
#define WIFI_MAX_RETRY 10

/* ====================================================================
 * 2. Module-local handles & static storage (.bss in internal SRAM)
 *    Note: app_storage and pipe_storage MUST reside in internal SRAM
 *    because they hold FreeRTOS task stacks.
 * ==================================================================== */

static app_t s_app = NULL;
static wifi_t s_wifi = NULL;
static ctrl_srv_t s_ctrl_srv = NULL;
static uart_t s_uart = NULL;
static ctrl_uart_t s_ctrl_uart = NULL;

static abuf_t s_buf_cmp = NULL;
static abuf_t s_buf_pcm = NULL;
static adec_t s_dec = NULL;
static ai2s_t s_i2s_tx = NULL;
static asrc_tcp_t s_src_tcp = NULL;
static asrc_radio_t s_src_radio = NULL;
static pipe_t s_pipe = NULL;

static app_storage_handle_t s_app_storage;
static wifi_handle_storage_t s_wifi_storage;
static ctrl_srv_handle_storage_t s_ctrl_srv_storage;
static asrc_tcp_handle_storage_t s_src_tcp_storage;
static asrc_radio_handle_storage_t s_src_radio_storage;
static pipe_handle_storage_t s_pipe_storage;
static uart_storage_handle_t s_uart_storage;
static ctrl_uart_storage_handle_t s_cuart_storage;

/* ====================================================================
 * 3. Per-subsystem init helpers
 * ==================================================================== */

static int init_nvs(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);
  return 0;
}

static int init_app(void) {
  app_cfg_t cfg = {0};
  app_err_t err = app_init(&s_app_storage, &cfg, &s_app);
  if (err != APP_OK) {
    ESP_LOGE(TAG, "app_init failed: %s", app_err_to_str(err));
    return -1;
  }
  return 0;
}

static int init_audio_buffers(void) {
  abuf_cfg_t cmp_cfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = PIPE_DEFAULT_CMP_BUF_BYTES,
      .frame_size = 1U,
  };
  if (abuf_create(&cmp_cfg, &s_buf_cmp) != ABUF_OK) {
    ESP_LOGE(TAG, "abuf_create(buf_cmp) failed");
    return -1;
  }

  abuf_cfg_t pcm_cfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = PIPE_DEFAULT_PCM_BUF_BYTES,
      .frame_size = 4U, /* Default 16-bit stereo; reinitialized per track */
  };
  if (abuf_create(&pcm_cfg, &s_buf_pcm) != ABUF_OK) {
    ESP_LOGE(TAG, "abuf_create(buf_pcm) failed");
    return -1;
  }
  return 0;
}

static int init_decoder(void) {
  adec_init();

  adec_cfg_t cfg = {
      .codec = ADEC_CODEC_MP3, /* Reinitialized per track via adec_reinit() */
  };
  if (adec_create(&cfg, &s_dec) != ADEC_OK) {
    ESP_LOGE(TAG, "adec_create failed");
    return -1;
  }
  return 0;
}

static int init_i2s_tx(void) {
  ai2s_cfg_t cfg = {
      .port = I2S_TX_PORT,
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
              .mclk_gpio = I2S_TX_MCLK_PIN,
              .bclk_gpio = I2S_TX_BCLK_PIN,
              .ws_gpio = I2S_TX_WS_PIN,
              .dout_gpio = I2S_TX_DOUT_PIN,
              .din_gpio = -1,
          },
      .dma_cfg =
          {
              .dma_buf_count = 8U,
              .dma_buf_len = 256U,
              .auto_clear = true,
          },
  };
  if (ai2s_create(&cfg, &s_i2s_tx) != AI2S_OK) {
    ESP_LOGE(TAG, "ai2s_create(i2s_tx) failed");
    return -1;
  }
  return 0;
}

static int init_asrc_tcp(void) {
  asrc_tcp_cfg_t cfg = {
      .chunk_bytes = 8192U,
      .connect_timeout_ms = 3000U,
      .chunk_timeout_ms = 4000U,
      .poll_step_ms = ASRC_TCP_DEFAULT_POLL_MS,
  };
  if (asrc_tcp_init(&s_src_tcp_storage, &cfg, &s_src_tcp) != ASRC_TCP_OK) {
    ESP_LOGE(TAG, "asrc_tcp_init failed");
    return -1;
  }
  return 0;
}

static int init_asrc_radio(void) {
  asrc_radio_cfg_t cfg = {
      .connect_timeout_ms = ASRC_RADIO_DEFAULT_CONN_TMO_MS,
      .read_timeout_ms = ASRC_RADIO_DEFAULT_READ_TMO_MS,
      .poll_step_ms = ASRC_RADIO_DEFAULT_POLL_MS,
      .max_redirects = ASRC_RADIO_DEFAULT_MAX_REDIRECTS,
  };
  if (asrc_radio_init(&s_src_radio_storage, &cfg, &s_src_radio) !=
      ASRC_RADIO_OK) {
    ESP_LOGE(TAG, "asrc_radio_init failed");
    return -1;
  }
  return 0;
}

static int init_pipe(void) {
  pipe_cfg_t cfg = {
      .i2s_tx = s_i2s_tx,
      .dec = s_dec,
      .buf_cmp = s_buf_cmp,
      .buf_pcm = s_buf_pcm,
      .src_tcp = s_src_tcp,
      .src_radio = s_src_radio,
      .i2s_rx = NULL, /* I2S DIN not implemented in pipe yet */
      .cmp_buf_bytes = PIPE_DEFAULT_CMP_BUF_BYTES,
      .pcm_buf_bytes = PIPE_DEFAULT_PCM_BUF_BYTES,
      .prebuffer_bytes = PIPE_PREBUFFER_BYTES,
      .on_evt = app_pipe_on_evt_cb,
      .user_ctx = s_app,
  };
  if (pipe_init(&s_pipe_storage, &cfg, &s_pipe) != PIPE_OK) {
    ESP_LOGE(TAG, "pipe_init failed");
    return -1;
  }
  return 0;
}

static int init_wifi(void) {
  wifi_cfg_t cfg = {
      .ssid = WIFI_SSID,
      .password = WIFI_PASS,
      .on_event = app_wifi_on_evt_cb,
      .user_ctx = s_app,
      .auto_reconnect = true,
      .max_retry = WIFI_MAX_RETRY,
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
  };
  if (wifi_init(&s_wifi_storage, &cfg, &s_wifi) != WIFI_OK) {
    ESP_LOGE(TAG, "wifi_init failed");
    return -1;
  }
  return 0;
}

static int init_ctrl_srv(void) {
  ctrl_srv_cfg_t cfg = {
      .port = 0, /* CTRL_SRV_DEFAULT_PORT */
      .user_ctx = s_app,
      .on_cmd = app_ctrl_srv_on_cmd_cb,
      .on_evt = app_ctrl_srv_on_evt_cb,
  };
  if (ctrl_srv_init(&s_ctrl_srv_storage, &cfg, &s_ctrl_srv) != CTRL_SRV_OK) {
    ESP_LOGE(TAG, "ctrl_srv_init failed");
    return -1;
  }
  return 0;
}

static int init_uart(void) {
  uart_cfg_t cfg = {
      .port = UART_BT_PORT,
      .baud_rate = UART_BT_BAUD,
      .cts_gpio = -1,
      .rts_gpio = -1,
      .rx_gpio = UART_BT_RX_PIN,
      .tx_gpio = UART_BT_TX_PIN,
      .data_bits = UART_DATA_8_BITS,
      .stop_bits = UART_STOP_BITS_1,
      .parity = UART_PARITY_DISABLE,
      .tx_buf_size = UART_BT_BUF_SIZE,
      .rx_buf_size = UART_BT_BUF_SIZE,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
  };
  uart_err_t err = uart_init(&s_uart_storage, &cfg, &s_uart);
  if (err != UART_OK) {
    ESP_LOGE(TAG, "uart_init failed: %d", (int)err);
    return -1;
  }
  return 0;
}

static int init_ctrl_uart(void) {
  ctrl_uart_cfg_t cfg = {
      .uart = s_uart,
      .on_evt = app_ctrl_uart_on_evt_cb,
      .user_ctx = s_app,
  };
  ctrl_uart_err_t err =
      ctrl_uart_init(&s_cuart_storage, &cfg, &s_ctrl_uart);
  if (err != CTRL_UART_OK) {
    ESP_LOGE(TAG, "ctrl_uart_init failed: %s", ctrl_uart_err_to_str(err));
    return -1;
  }
  return 0;
}

/* ====================================================================
 * 4. Entry point
 * ==================================================================== */

void app_main(void) {
  if (init_nvs() != 0 || init_app() != 0 || init_audio_buffers() != 0 ||
      init_decoder() != 0 || init_i2s_tx() != 0 || init_asrc_tcp() != 0 ||
      init_asrc_radio() != 0 || init_pipe() != 0 || init_wifi() != 0 ||
      init_ctrl_srv() != 0 || init_uart() != 0 || init_ctrl_uart() != 0) {
    ESP_LOGE(TAG, "System initialization aborted");
    return;
  }

  if (app_set_handles(s_app, s_wifi, s_ctrl_srv, s_pipe) != APP_OK ||
      app_set_ctrl_uart(s_app, s_ctrl_uart) != APP_OK) {
    ESP_LOGE(TAG, "Failed to bind subsystem handles to APP");
    return;
  }

  if (app_start_system(s_app) != APP_OK) {
    ESP_LOGE(TAG, "app_start_system failed");
    return;
  }

  ESP_LOGI(TAG, "System initialized and started successfully");
}

/**
 * @file main.c
 * @brief Punkt wejścia aplikacji — inicjalizacja i spięcie wszystkich
 *        podsystemów (APP, WIFI, CTRL_SRV, PIPE, ASRC, ADEC, AI2S, ABUF).
 */

#include "abuf.h"
#include "adec.h"
#include "ai2s.h"
#include "app.h"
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
 * 1. Konfiguracja sprzętowa I2S TX (dostosuj piny do swojej płytki ESP32-S3)
 * ==================================================================== */
#define I2S_TX_PORT I2S_NUM_0
#define I2S_TX_MCLK_PIN 7
#define I2S_TX_BCLK_PIN 4
#define I2S_TX_WS_PIN 6
#define I2S_TX_DOUT_PIN 5

/* ====================================================================
 * 2. Uchwyty podsystemów
 * ==================================================================== */
static app_t app = NULL;
static wifi_t wifi = NULL;
static ctrl_srv_t ctrl_srv = NULL;

static abuf_t buf_cmp = NULL;
static abuf_t buf_pcm = NULL;
static adec_t dec = NULL;
static ai2s_t i2s_tx = NULL;
static asrc_tcp_t src_tcp = NULL;
static pipe_t audio_pipe = NULL;
static uart_t uart = NULL;
static ctrl_uart_t ctrl_uart = NULL;

/* ====================================================================
 * 3. Statyczne obszary pamięci (.bss w wewnętrznym SRAM)
 *    Uwaga: pipe_storage MUSI pozostać w wewnętrznym SRAM (stosy tasków
 * FreeRTOS)
 * ==================================================================== */
static app_handle_storage_t app_storage;
static wifi_handle_storage_t wifi_storage;
static ctrl_srv_handle_storage_t ctrl_srv_storage;
static asrc_tcp_handle_storage_t src_tcp_storage;
static pipe_handle_storage_t pipe_storage;
static ctrl_uart_storage_handle_t cuart_storage;
static uart_storage_handle_t uart_storage;

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  /* 1. Mediator APP (tworzony jako pierwszy, aby przekazać jego uchwyt
   *    jako user_ctx do callbacków WIFI, CTRL_SRV oraz PIPE) */
  app_cfg_t app_cfg = {0};
  if (app_init(&app_storage, &app_cfg, &app) != APP_OK) {
    ESP_LOGE(TAG, "app_init failed");
    return;
  }
  /* 2. Bufory kołowe SPSC (tablice danych w PSRAM, struktury kontrolne w SRAM)
   */
  abuf_cfg_t cmp_buf_cfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = PIPE_DEFAULT_CMP_BUF_BYTES,
      .frame_size = 1U,
  };
  if (abuf_create(&cmp_buf_cfg, &buf_cmp) != ABUF_OK) {
    ESP_LOGE(TAG, "abuf_create(buf_cmp) failed");
    return;
  }

  abuf_cfg_t pcm_buf_cfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = PIPE_DEFAULT_PCM_BUF_BYTES,
      .frame_size = 4U, /* Domyślnie 16-bit stereo; reinicjalizowane przy
                           starcie utworu */
  };
  if (abuf_create(&pcm_buf_cfg, &buf_pcm) != ABUF_OK) {
    ESP_LOGE(TAG, "abuf_create(buf_pcm) failed");
    return;
  }

  /* 3. Globalna rejestracja kodeków Espressif + utworzenie instancji dekodera
   */
  adec_init();

  adec_cfg_t dec_cfg = {
      .codec =
          ADEC_CODEC_MP3, /* Domyślny kodek; zmieniany przez adec_reinit() */
  };
  if (adec_create(&dec_cfg, &dec) != ADEC_OK) {
    ESP_LOGE(TAG, "adec_create failed");
    return;
  }

  /* 4. Wyjście sprzętowe I2S TX */
  ai2s_cfg_t i2s_tx_cfg = {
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
  if (ai2s_create(&i2s_tx_cfg, &i2s_tx) != AI2S_OK) {
    ESP_LOGE(TAG, "ai2s_create(i2s_tx) failed");
    return;
  }

  /* 5. Źródło strumienia TCP (PULL GCHK/DCHK, bufor RX w PSRAM) */
  asrc_tcp_cfg_t src_tcp_cfg = {
      .chunk_bytes = 8192U,
      .connect_timeout_ms = 3000U,
      .chunk_timeout_ms = 4000U,
      .poll_step_ms = ASRC_TCP_DEFAULT_POLL_MS,
  };
  if (asrc_tcp_init(&src_tcp_storage, &src_tcp_cfg, &src_tcp) != ASRC_TCP_OK) {
    ESP_LOGE(TAG, "asrc_tcp_init failed");
    return;
  }

  /* 6. Potok audio PIPE (wstrzyknięcie uchwytów driverów i buforów) */
  pipe_cfg_t pipe_cfg = {
      .i2s_tx = i2s_tx,
      .dec = dec,
      .buf_cmp = buf_cmp,
      .buf_pcm = buf_pcm,
      .src_tcp = src_tcp,
      .i2s_rx = NULL,
      .cmp_buf_bytes = PIPE_DEFAULT_CMP_BUF_BYTES,
      .pcm_buf_bytes = PIPE_DEFAULT_PCM_BUF_BYTES,
      .prebuffer_bytes = 8192U,
      .on_evt = app_pipe_on_evt_cb,
      .user_ctx = app,
  };
  if (pipe_init(&pipe_storage, &pipe_cfg, &audio_pipe) != PIPE_OK) {
    ESP_LOGE(TAG, "pipe_init failed");
    return;
  }

  /* 7. Moduł Wi-Fi oraz serwer sterujący CTRL_SRV */
  wifi_cfg_t wifi_cfg = {
      .ssid = "fiberway.pl_6c",
      .password = "28567911",
      .on_event = app_wifi_on_evt_cb,
      .user_ctx = app,
      .auto_reconnect = true,
      .max_retry = 10,
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
  };
  if (wifi_init(&wifi_storage, &wifi_cfg, &wifi) != WIFI_OK) {
    ESP_LOGE(TAG, "wifi_init failed");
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
    ESP_LOGE(TAG, "ctrl_srv_init failed");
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

  /* 8. Podpięcie wszystkich uchwytów do APP i start systemu */
  app_set_handles(app, wifi, ctrl_srv, audio_pipe);

  ctrl_uart_cfg_t ctrl_uart_cfg = {
      .uart = uart,
      .on_cmd = app_ctrl_uart_on_cmd_cb,
      .on_evt = app_ctrl_uart_on_evt_cb,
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
    ESP_LOGE(TAG, "couldn't start system...");
    return;
  }

  ESP_LOGI(TAG, "System initialized and started successfully");
}
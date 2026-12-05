/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "asrc_tcp.h"
#include "pipeline.h"
#include "wifi.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

static const char *TAG = "NET_TEST";

/* ====================================================================
 * Konfiguracja testu sieciowego
 * ==================================================================== */
#define TEST_WIFI_SSID "fiberway.pl_6c"
#define TEST_WIFI_PASS "28567911"
#define TEST_TCP_PORT 8000

/* 0 = strumień skompresowany (FLAC/WAV/MP3), 1 = surowy PCM 48kHz/16-bit/stereo
 */
#define TEST_USE_RAW_PCM 0
#define TEST_COMPRESSED_CODEC ADEC_CODEC_FLAC

#define EVT_WIFI_GOT_IP BIT0
#define EVT_STREAM_EOS BIT1
#define EVT_STREAM_ERROR BIT2

static EventGroupHandle_t s_evts;
static wifi_handle_storage_t s_wifi_storage;
static asrc_tcp_handle_storage_t s_tcp_storage;

typedef struct {
  _Atomic uint32_t rate;
  _Atomic uint8_t channels;
  _Atomic uint8_t bits;
  _Atomic uint32_t fmt_changes;
} stream_metrics_t;

static stream_metrics_t s_metrics;

static void on_wifi_event(void *ctx, wifi_evt_t evt,
                          const wifi_evt_data_t *data) {
  (void)ctx;
  (void)data;
  if (evt == WIFI_EVT_GOT_IP) {
    xEventGroupSetBits(s_evts, EVT_WIFI_GOT_IP);
  }
}

static void on_pipe_event(const pipeline_event_t *evt, void *user_ctx) {
  (void)user_ctx;
  if (!evt) {
    return;
  }
  switch (evt->type) {
  case PIPE_EVT_FORMAT_CHANGED:
    atomic_store(&s_metrics.rate, evt->info.sample_rate);
    atomic_store(&s_metrics.channels, evt->info.channels);
    atomic_store(&s_metrics.bits, evt->info.bits);
    atomic_fetch_add(&s_metrics.fmt_changes, 1U);
    break;
  case PIPE_EVT_EOS:
    xEventGroupSetBits(s_evts, EVT_STREAM_EOS);
    break;
  case PIPE_EVT_ERROR:
    xEventGroupSetBits(s_evts, EVT_STREAM_ERROR);
    break;
  default:
    break;
  }
}

static void init_nvs(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}

void app_main(void) {
  init_nvs();
  s_evts = xEventGroupCreate();

  /* 1. Połączenie Wi-Fi STA (WIFI_PS_NONE = minimalny jitter TCP) */
  wifi_t wifi = NULL;
  wifi_cfg_t wcfg = {
      .ssid = TEST_WIFI_SSID,
      .password = TEST_WIFI_PASS,
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
      .max_retry = 10,
      .auto_reconnect = true,
      .on_event = on_wifi_event,
  };
  ESP_ERROR_CHECK(
      wifi_init(&s_wifi_storage, &wcfg, &wifi) == WIFI_OK ? ESP_OK : ESP_FAIL);
  ESP_ERROR_CHECK(wifi_start(wifi) == WIFI_OK ? ESP_OK : ESP_FAIL);

  uint8_t mac[6] = {0};
  esp_wifi_get_mac(WIFI_IF_STA, mac);
  ESP_LOGI(TAG, "STA MAC: %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);

  ESP_LOGI(TAG, "Laczenie z Wi-Fi '%s'...", TEST_WIFI_SSID);
  xEventGroupWaitBits(s_evts, EVT_WIFI_GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);

  char ip_str[16] = {0};
  int8_t rssi = 0;
  wifi_get_ip(wifi, ip_str, sizeof(ip_str));
  wifi_get_rssi(wifi, &rssi);
  ESP_LOGI(TAG, "Polaczono! IP ESP32: %s | RSSI: %d dBm", ip_str, (int)rssi);

  /* 2. Inicjalizacja źródła TCP: connect_timeout_ms < 1000 ms (limit kolejki
   * pipeline) */
  asrc_tcp_t tcp_src = NULL;
  asrc_tcp_cfg_t tcfg = {
      .mode = ASRC_TCP_MODE_SERVER,
      .port = TEST_TCP_PORT,
      .connect_timeout_ms = 800,
      .recv_timeout_ms = 200,
      .frame_align_bytes = TEST_USE_RAW_PCM ? 4U : 0U,
  };
  ESP_ERROR_CHECK(asrc_tcp_init(&s_tcp_storage, &tcfg, &tcp_src) == ASRC_TCP_OK
                      ? ESP_OK
                      : ESP_FAIL);

  /* 3. Konfiguracja i start potoku audio z buforami w PSRAM (MCLK wyłączony) */
  pipeline_t pipe = NULL;
  pipeline_cfg_t pcfg = {
      .i2s_cfg =
          {
              .port = I2S_NUM_0,
              .role = I2S_ROLE_MASTER,
              .is_tx = true,
              .audio_cfg =
                  {.rate = 48000, .bits = 16, .mode = 2, .frame_size = 4},
              .gpio_cfg = {.mclk_gpio = -1,
                           .bclk_gpio = 5,
                           .ws_gpio = 6,
                           .dout_gpio = 7,
                           .din_gpio = -1},
              .dma_cfg = {.dma_buf_count = 6,
                          .dma_buf_len = 512,
                          .auto_clear = true},
          },
      .cmp_buf_bytes = 512U * 1024U,
      .pcm_buf_bytes = 256U * 1024U,
      .prebuffer_bytes = 16U * 1024U,
      .event_cb = on_pipe_event,
  };
  ESP_ERROR_CHECK(pipeline_create(&pcfg, &pipe) == PIPE_OK ? ESP_OK : ESP_FAIL);
  ESP_ERROR_CHECK(pipeline_start(pipe) == PIPE_OK ? ESP_OK : ESP_FAIL);

  uint32_t session_id = 0;

  /* 4. Pętla kolejnych testów strumieniowych po Wi-Fi */
  while (1) {
    session_id++;
    xEventGroupClearBits(s_evts, EVT_STREAM_EOS | EVT_STREAM_ERROR);

    atomic_store(&s_metrics.rate, TEST_USE_RAW_PCM ? 48000U : 0U);
    atomic_store(&s_metrics.channels, TEST_USE_RAW_PCM ? 2U : 0U);
    atomic_store(&s_metrics.bits, TEST_USE_RAW_PCM ? 16U : 0U);
    atomic_store(&s_metrics.fmt_changes, 0U);

    size_t sram_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    pipeline_src_cfg_t scfg = {0};
#if TEST_USE_RAW_PCM
    ai2s_audio_cfg_t pcm_cfg = {
        .rate = 48000, .bits = 16, .mode = 2, .frame_size = 4};
    asrc_tcp_fill_raw_pcm_cfg(tcp_src, "wifi_raw_pcm", &pcm_cfg, &scfg);
#else
    asrc_tcp_fill_compressed_cfg(tcp_src, "wifi_compressed",
                                 TEST_COMPRESSED_CODEC, &scfg);
#endif

    ESP_LOGI(TAG, "=== SESJA #%lu: Oczekiwanie na strumien na %s:%u ===",
             (unsigned long)session_id, ip_str, (unsigned)TEST_TCP_PORT);

    /* Odświeżamy accept() co 800 ms bez blokowania kolejki komend pipeline */
    while (pipeline_cmd_play(pipe, &scfg) != PIPE_OK) {
      vTaskDelay(pdMS_TO_TICKS(20));
    }
    asrc_tcp_reset_diag(tcp_src);

    int64_t t_start_us = esp_timer_get_time();
    EventBits_t bits =
        xEventGroupWaitBits(s_evts, EVT_STREAM_EOS | EVT_STREAM_ERROR, pdTRUE,
                            pdFALSE, portMAX_DELAY);
    int64_t elapsed_ms = (esp_timer_get_time() - t_start_us) / 1000;

    /* Krótka pauza na domknięcie cleanup_active_stream() w pipe_ctrl_task */
    vTaskDelay(pdMS_TO_TICKS(50));

    asrc_tcp_diag_t tdiag = asrc_tcp_get_diag(tcp_src);
    pipeline_diag_t pdiag = {0};
    pipeline_get_diag(pipe, &pdiag);
    wifi_get_rssi(wifi, &rssi);

    size_t sram_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    uint32_t rate = atomic_load(&s_metrics.rate);
    uint8_t ch = atomic_load(&s_metrics.channels);
    uint8_t bit_depth = atomic_load(&s_metrics.bits);
    uint32_t out_frame_bytes =
        (uint32_t)ch * ((bit_depth == 24U) ? 4U : (bit_depth / 8U));

    bool got_eos =
        ((bits & EVT_STREAM_EOS) != 0U) && ((bits & EVT_STREAM_ERROR) == 0U);
    bool tcp_ok = (tdiag.err_cnt == 0U) && (tdiag.rx_bytes > 0U);
    bool i2s_ok = (pdiag.i2s_diag.wr_bytes > 0U) && (out_frame_bytes > 0U) &&
                  (pdiag.i2s_diag.wr_bytes ==
                   (uint64_t)pdiag.i2s_diag.wr_frames * out_frame_bytes);
#if TEST_USE_RAW_PCM
    bool exact_bytes_ok = (tdiag.rx_bytes == pdiag.i2s_diag.wr_bytes);
#else
    bool exact_bytes_ok = true;
#endif
    bool mem_ok = (sram_after >= sram_before) && (psram_after >= psram_before);
    bool all_pass = got_eos && tcp_ok && i2s_ok && exact_bytes_ok && mem_ok;

    uint32_t audio_ms =
        (rate > 0U)
            ? (uint32_t)(((uint64_t)pdiag.i2s_diag.wr_frames * 1000ULL) / rate)
            : 0U;

    ESP_LOGI(TAG, "--------------------------------------------------");
    ESP_LOGI(TAG, "WYNIK SESJI #%lu: %s", (unsigned long)session_id,
             all_pass ? "[PASS]" : "[FAIL]");
    ESP_LOGI(TAG, "Format: %lu Hz, %u ch, %u-bit | RSSI: %d dBm",
             (unsigned long)rate, (unsigned)ch, (unsigned)bit_depth, (int)rssi);
    ESP_LOGI(TAG, "TCP RX: %llu B (recv=%lu, timeouts=%lu, errs=%lu)",
             tdiag.rx_bytes, (unsigned long)tdiag.recv_calls,
             (unsigned long)tdiag.timeout_cnt, (unsigned long)tdiag.err_cnt);
    ESP_LOGI(TAG, "I2S TX: %lu B, %lu frames | Audio: %lu ms (wall: %lld ms)",
             (unsigned long)pdiag.i2s_diag.wr_bytes,
             (unsigned long)pdiag.i2s_diag.wr_frames, (unsigned long)audio_ms,
             elapsed_ms);
    ESP_LOGI(TAG, "Heap delta: SRAM %+d B, PSRAM %+d B",
             (int)((int64_t)sram_after - (int64_t)sram_before),
             (int)((int64_t)psram_after - (int64_t)psram_before));
    ESP_LOGI(TAG, "--------------------------------------------------");
  }
}
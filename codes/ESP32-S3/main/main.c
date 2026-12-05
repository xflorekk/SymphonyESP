/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "abuf.h"
#include "adec.h"
#include "ai2s.h"
#include "asrc_tcp.h"
#include "pipeline.h"

#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static const char *TAG = "DIAG_TEST";

/* === Dane Wi-Fi oraz adres serwera PC === */
#define WIFI_SSID "fiberway.pl_6c"
#define WIFI_PASS "28567911"
#define PC_SERVER_IP "10.0.1.128"
#define PC_SERVER_PORT 9000

/* === Konfiguracja sprzętowa wyjścia I2S DAC === */
#define DAC_MCLK_GPIO (-1)
#define DAC_BCLK_GPIO 5
#define DAC_WS_GPIO 6
#define DAC_DOUT_GPIO 7

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1
#define PIPE_EVT_BIT_EOS BIT2
#define PIPE_EVT_BIT_ERR BIT3

static EventGroupHandle_t s_evts;
static int s_wifi_retry_num = 0;

static _Atomic uint32_t s_cur_rate = 0;
static _Atomic uint8_t s_cur_ch = 0;
static _Atomic uint8_t s_cur_bits = 0;

static asrc_tcp_handle_storage_t s_tcp_storage;
static asrc_tcp_t s_tcp = NULL;
static pipeline_t s_pipe = NULL;

typedef struct {
  uint64_t base_i2s_frames;
  uint64_t base_i2s_bytes;
  uint64_t prev_rx_bytes;
  uint64_t prev_dec_out_bytes;
  uint64_t prev_i2s_bytes;
  int64_t last_sample_us;
} diag_baseline_t;

/* ============================================================================
 * 1. ETAP 1: Izolowany test PSRAM (abuf) -> I2S DMA (ai2s) przy 96 kHz / 24-bit
 * ============================================================================
 */
static void run_isolated_i2s_psram_probe(void) {
  ESP_LOGI(TAG, "\n=== ETAP 1: Izolowany test PSRAM (abuf) -> I2S TX "
                "(96kHz/24bit, 768 KB/s) ===");

  abuf_t test_buf = NULL;
  abuf_cfg_t bcfg = {
      .mem = ABUF_MEM_PSRAM,
      .capacity_bytes = 256U * 1024U,
      .frame_size = 8U, /* 32-bit kontener * 2 kanały */
  };
  configASSERT(abuf_create(&bcfg, &test_buf) == ABUF_OK);

  ai2s_t test_i2s = NULL;
  ai2s_cfg_t icfg = {
      .port = I2S_NUM_0,
      .role = I2S_ROLE_MASTER,
      .is_tx = true,
      .audio_cfg = {.rate = 96000U, .bits = 24U, .mode = 2U, .frame_size = 8U},
      .gpio_cfg = {.mclk_gpio = DAC_MCLK_GPIO,
                   .bclk_gpio = DAC_BCLK_GPIO,
                   .ws_gpio = DAC_WS_GPIO,
                   .dout_gpio = DAC_DOUT_GPIO,
                   .din_gpio = -1},
      .dma_cfg = {.dma_buf_count = 8U, .dma_buf_len = 480U, .auto_clear = true},
  };
  configASSERT(ai2s_create(&icfg, &test_i2s) == AI2S_OK);
  configASSERT(ai2s_enable(test_i2s) == AI2S_OK);

  /* Wstępne napełnienie bufora 128 KB ciszy w PSRAM */
  void *wptr = NULL;
  size_t wacq = 0;
  if (abuf_write_acquire(test_buf, &wptr, 128U * 1024U, &wacq) == ABUF_OK &&
      wacq > 0U) {
    memset(wptr, 0, wacq);
    abuf_write_commit(test_buf, wacq);
  }

  const uint32_t target_frames = 48000U; /* 0.50 s przy 96 kHz = 384 000 B */
  uint32_t sent_frames = 0U;
  int64_t t0_us = esp_timer_get_time();

  while (sent_frames < target_frames) {
    /* Uzupełnij PSRAM abuf jeśli jest miejsce */
    if (abuf_write_acquire(test_buf, &wptr, 16U * 1024U, &wacq) == ABUF_OK &&
        wacq > 0U) {
      memset(wptr, 0, wacq);
      abuf_write_commit(test_buf, wacq);
    }

    void *rptr = NULL;
    size_t racq = 0;
    if (abuf_read_acquire(test_buf, &rptr, 4096U, &racq) == ABUF_OK &&
        racq > 0U) {
      size_t written = 0;
      ai2s_err_t werr = ai2s_write(test_i2s, rptr, racq, &written);
      abuf_read_release(test_buf, (werr == AI2S_OK) ? written : 0U);
      if (werr != AI2S_OK) {
        ESP_LOGE(TAG, "[ETAP 1 FAIL] ai2s_write zwrocil blad: %s",
                 ai2s_err_to_str(werr));
        break;
      }
      sent_frames += (uint32_t)(written / 8U);
    }
  }

  int64_t dt_ms = (esp_timer_get_time() - t0_us) / 1000LL;
  ai2s_diag_t idiag = {0};
  abuf_diag_t bdiag = {0};
  (void)ai2s_get_diag(test_i2s, &idiag);
  (void)abuf_get_diag(test_buf, &bdiag);

  double rate_kbps =
      (dt_ms > 0) ? ((double)idiag.wr_bytes / 1024.0) / ((double)dt_ms / 1000.0)
                  : 0.0;

  ESP_LOGI(TAG,
           "[ETAP 1 WYNIK] czas=%lld ms (oczekiwane ~460-510 ms) | "
           "I2S_frm=%lu B=%lu err=%lu | abuf(wr=%llu rd=%llu udf=%lu) | "
           "przepustowosc=%.1f KB/s",
           (long long)dt_ms, (unsigned long)idiag.wr_frames,
           (unsigned long)idiag.wr_bytes, (unsigned long)idiag.wr_err_cnt,
           (unsigned long long)bdiag.fr_written,
           (unsigned long long)bdiag.fr_read, (unsigned long)bdiag.fr_underrun,
           rate_kbps);

  if (idiag.wr_err_cnt > 0U || dt_ms > 650LL) {
    ESP_LOGE(TAG, "[ETAP 1 WERDYKT] PROBLEM SPRZETOWY: Magistrala PSRAM lub "
                  "sterownik ai2s nie wyrabia przy 96kHz/24bit!");
  } else {
    ESP_LOGI(TAG, "[ETAP 1 WERDYKT] OK: PSRAM + ai2s dzialaja bezblednie przy "
                  "96kHz/24bit (768 KB/s).");
  }

  (void)ai2s_disable(test_i2s);
  (void)ai2s_destroy(test_i2s);
  (void)abuf_destroy(test_buf);
}

/* ============================================================================
 * 2. Wi-Fi oraz callbacki potoku
 * ============================================================================
 */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
  (void)arg;
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    wifi_event_sta_disconnected_t *disc =
        (wifi_event_sta_disconnected_t *)event_data;
    ESP_LOGW(TAG, "[WIFI] Rozlaczono (reason=%d), proba %d/10...",
             disc ? disc->reason : -1, s_wifi_retry_num + 1);
    if (s_wifi_retry_num < 10) {
      esp_wifi_connect();
      s_wifi_retry_num++;
    } else {
      xEventGroupSetBits(s_evts, WIFI_FAIL_BIT);
    }
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "Polaczono z Wi-Fi, IP ESP32: " IPSTR,
             IP2STR(&event->ip_info.ip));
    s_wifi_retry_num = 0;
    xEventGroupSetBits(s_evts, WIFI_CONNECTED_BIT);
  }
}

static bool wifi_connect_blocking(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

  wifi_config_t wifi_config = {
      .sta =
          {
              .ssid = WIFI_SSID,
              .password = WIFI_PASS,
              .threshold.authmode = WIFI_AUTH_WPA2_PSK,
          },
  };
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

  EventBits_t bits =
      xEventGroupWaitBits(s_evts, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE,
                          pdFALSE, pdMS_TO_TICKS(15000));
  return ((bits & WIFI_CONNECTED_BIT) != 0U);
}

static void on_pipeline_event(const pipeline_event_t *evt, void *user_ctx) {
  (void)user_ctx;
  if (evt == NULL) {
    return;
  }
  switch (evt->type) {
  case PIPE_EVT_FORMAT_CHANGED:
    atomic_store(&s_cur_rate, evt->info.sample_rate);
    atomic_store(&s_cur_ch, evt->info.channels);
    atomic_store(&s_cur_bits, evt->info.bits);
    ESP_LOGI(TAG, "[FMT] %lu Hz | %u ch | %u-bit | bitrate=%lu bps",
             (unsigned long)evt->info.sample_rate, evt->info.channels,
             evt->info.bits, (unsigned long)evt->info.bitrate);
    break;
  case PIPE_EVT_EOS:
    xEventGroupSetBits(s_evts, PIPE_EVT_BIT_EOS);
    break;
  case PIPE_EVT_ERROR:
    ESP_LOGE(TAG, "[PIPE] Blad krytyczny potoku: %s (%d)",
             pipeline_err_to_str(evt->err), (int)evt->err);
    xEventGroupSetBits(s_evts, PIPE_EVT_BIT_ERR);
    break;
  default:
    break;
  }
}

/* ============================================================================
 * 3. Pełny zrzut telemetrii 5 ogniw + automatyczny werdykt przyczyny
 * ============================================================================
 */
static void print_full_stage_telemetry(const char *track_name,
                                       diag_baseline_t *base) {
  int64_t now_us = esp_timer_get_time();
  double dt_s = (double)(now_us - base->last_sample_us) / 1000000.0;
  if (dt_s < 0.05) {
    dt_s = 0.05;
  }

  asrc_tcp_diag_t td = asrc_tcp_get_diag(s_tcp);
  pipeline_diag_t pd = {0};
  (void)pipeline_get_diag(s_pipe, &pd);

  uint64_t cmp_fill_b =
      (uint64_t)pd.buf_cmp_diag.fr_fill * pd.buf_cmp_diag.fr_size;
  uint64_t cmp_cap_b =
      (uint64_t)pd.buf_cmp_diag.fr_capacity * pd.buf_cmp_diag.fr_size;
  uint64_t cmp_in_b = pd.buf_cmp_diag.fr_written * pd.buf_cmp_diag.fr_size;
  uint64_t cmp_out_b = pd.buf_cmp_diag.fr_read * pd.buf_cmp_diag.fr_size;

  uint64_t pcm_fill_b =
      (uint64_t)pd.buf_pcm_diag.fr_fill * pd.buf_pcm_diag.fr_size;
  uint64_t pcm_cap_b =
      (uint64_t)pd.buf_pcm_diag.fr_capacity * pd.buf_pcm_diag.fr_size;
  uint64_t pcm_in_b = pd.buf_pcm_diag.fr_written * pd.buf_pcm_diag.fr_size;
  uint64_t pcm_out_b = pd.buf_pcm_diag.fr_read * pd.buf_pcm_diag.fr_size;

  uint64_t i2s_frm = pd.i2s_diag.wr_frames - base->base_i2s_frames;
  uint64_t i2s_b = pd.i2s_diag.wr_bytes - base->base_i2s_bytes;

  double net_kbps =
      ((double)(td.rx_bytes - base->prev_rx_bytes) / 1024.0) / dt_s;
  double dec_kbps =
      ((double)(pd.dec_diag.bytes_out - base->prev_dec_out_bytes) / 1024.0) /
      dt_s;
  double i2s_kbps = ((double)(i2s_b - base->prev_i2s_bytes) / 1024.0) / dt_s;

  base->prev_rx_bytes = td.rx_bytes;
  base->prev_dec_out_bytes = pd.dec_diag.bytes_out;
  base->prev_i2s_bytes = i2s_b;
  base->last_sample_us = now_us;

  ESP_LOGI(TAG, "[%s | st=%s | %lu/%u/%u | SRAM=%u B]", track_name,
           pipeline_state_to_str(pd.state),
           (unsigned long)atomic_load(&s_cur_rate),
           (unsigned)atomic_load(&s_cur_ch), (unsigned)atomic_load(&s_cur_bits),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

  ESP_LOGI(
      TAG,
      "  1.TCP : conn=%d req=%lu done=%lu short=%lu | RX=%llu B (%.1f KB/s) "
      "| rtt(hdr=%lu max=%lu ms) | err(sock=%lu proto=%lu tmo=%lu)",
      td.is_connected ? 1 : 0, (unsigned long)td.chunks_requested,
      (unsigned long)td.chunks_completed, (unsigned long)td.short_chunks,
      (unsigned long long)td.rx_bytes, net_kbps, (unsigned long)td.last_rtt_ms,
      (unsigned long)td.max_rtt_ms, (unsigned long)td.sock_err_cnt,
      (unsigned long)td.proto_err_cnt, (unsigned long)td.timeout_cnt);

  ESP_LOGI(TAG,
           "  2.CMP : fill=%llu/%llu B (%u%%) | in=%llu B out=%llu B | "
           "ovf=%lu udf=%lu",
           (unsigned long long)cmp_fill_b, (unsigned long long)cmp_cap_b,
           cmp_cap_b > 0 ? (unsigned)((cmp_fill_b * 100ULL) / cmp_cap_b) : 0U,
           (unsigned long long)cmp_in_b, (unsigned long long)cmp_out_b,
           (unsigned long)pd.buf_cmp_diag.fr_overrun,
           (unsigned long)pd.buf_cmp_diag.fr_underrun);

  ESP_LOGI(TAG,
           "  3.DEC : frm=%lu err=%lu (pipe_err=%lu) | in=%llu B -> out=%llu B "
           "(%.1f KB/s)",
           (unsigned long)pd.dec_diag.frames_decoded,
           (unsigned long)pd.dec_diag.errors, (unsigned long)pd.dec_err_cnt,
           (unsigned long long)pd.dec_diag.bytes_in,
           (unsigned long long)pd.dec_diag.bytes_out, dec_kbps);

  ESP_LOGI(TAG,
           "  4.PCM : fill=%llu/%llu B (%u%%) fr_sz=%lu | in=%llu B out=%llu B "
           "| abuf_udf=%lu pipe_udf=%lu",
           (unsigned long long)pcm_fill_b, (unsigned long long)pcm_cap_b,
           pcm_cap_b > 0 ? (unsigned)((pcm_fill_b * 100ULL) / pcm_cap_b) : 0U,
           (unsigned long)pd.buf_pcm_diag.fr_size, (unsigned long long)pcm_in_b,
           (unsigned long long)pcm_out_b,
           (unsigned long)pd.buf_pcm_diag.fr_underrun,
           (unsigned long)pd.pcm_underruns);

  ESP_LOGI(TAG,
           "  5.I2S : en=%d reconf=%lu | frm=%llu B=%llu (%.1f KB/s) | "
           "wr_err=%lu",
           pd.i2s_diag.is_enabled ? 1 : 0,
           (unsigned long)pd.i2s_diag.reconfig_cnt, (unsigned long long)i2s_frm,
           (unsigned long long)i2s_b, i2s_kbps,
           (unsigned long)pd.i2s_diag.wr_err_cnt);
}

static void diagnose_bottleneck(const char *track_name, bool is_raw_pcm,
                                bool got_eos) {
  asrc_tcp_diag_t td = asrc_tcp_get_diag(s_tcp);
  pipeline_diag_t pd = {0};
  (void)pipeline_get_diag(s_pipe, &pd);

  uint64_t cmp_fill_b =
      (uint64_t)pd.buf_cmp_diag.fr_fill * pd.buf_cmp_diag.fr_size;
  uint64_t cmp_cap_b =
      (uint64_t)pd.buf_cmp_diag.fr_capacity * pd.buf_cmp_diag.fr_size;
  uint64_t cmp_in_b = pd.buf_cmp_diag.fr_written * pd.buf_cmp_diag.fr_size;

  uint64_t pcm_fill_b =
      (uint64_t)pd.buf_pcm_diag.fr_fill * pd.buf_pcm_diag.fr_size;
  uint64_t pcm_cap_b =
      (uint64_t)pd.buf_pcm_diag.fr_capacity * pd.buf_pcm_diag.fr_size;

  ESP_LOGW(TAG, ">>> ANALIZA PRZYCZYNY DLA '%s' <<<", track_name);

  if (got_eos && pd.pcm_underruns <= 5U && td.sock_err_cnt == 0U &&
      td.timeout_cnt == 0U && pd.dec_err_cnt == 0U) {
    ESP_LOGI(TAG,
             "  [WERDYKT] SUKCES: Caly strumien przeszledl bez bledow "
             "(pipe_udf=%lu).",
             (unsigned long)pd.pcm_underruns);
    return;
  }

  /* 1. Sprawdzenie zacięcia wewnątrz żądania TCP */
  if (td.chunks_requested > td.chunks_completed || td.timeout_cnt > 0U ||
      td.sock_err_cnt > 0U || td.proto_err_cnt > 0U) {
    ESP_LOGE(TAG,
             "  [WINOWAJCA 1: SIEC / asrc_tcp] Zatrzymanie w trakcie odbioru "
             "bloku #%lu (req=%lu, done=%lu, offset=%lu B, max_rtt=%lu ms, "
             "sock=%lu, proto=%lu, tmo=%lu). Bufory cmp=%llu B i pcm=%llu B "
             "wyschly z braku danych z Wi-Fi.",
             (unsigned long)(td.chunks_completed + 1U),
             (unsigned long)td.chunks_requested,
             (unsigned long)td.chunks_completed,
             (unsigned long)td.current_offset, (unsigned long)td.max_rtt_ms,
             (unsigned long)td.sock_err_cnt, (unsigned long)td.proto_err_cnt,
             (unsigned long)td.timeout_cnt, (unsigned long long)cmp_fill_b,
             (unsigned long long)pcm_fill_b);
  }

  /* 2. Sprawdzenie zatoru między asrc_tcp a buf_cmp (pipe_in_task) */
  uint64_t target_in_b =
      is_raw_pcm ? (pd.buf_pcm_diag.fr_written * pd.buf_pcm_diag.fr_size)
                 : cmp_in_b;
  if (td.rx_bytes > target_in_b + 8192ULL) {
    ESP_LOGE(
        TAG,
        "  [WINOWAJCA 2: ETAP IN (pipeline_in.c)] asrc_tcp odebral %llu B, "
        "ale do bufora abuf trafilo tylko %llu B (roznica %llu B utknela "
        "w pipe_in_task!).",
        (unsigned long long)td.rx_bytes, (unsigned long long)target_in_b,
        (unsigned long long)(td.rx_bytes - target_in_b));
  }

  /* 3. Sprawdzenie dekodera adec / pipe_dec */
  if (!is_raw_pcm &&
      (pd.dec_diag.errors > 0U || pd.dec_err_cnt > 0U ||
       (cmp_cap_b > 0ULL && cmp_fill_b > (cmp_cap_b * 3ULL) / 4ULL &&
        pcm_fill_b == 0ULL))) {
    ESP_LOGE(TAG,
             "  [WINOWAJCA 3: DEKODER (adec / pipeline_dec.c)] buf_cmp pelny "
             "(%llu/%llu B), a buf_pcm pusty lub bledy dekodera (err=%lu).",
             (unsigned long long)cmp_fill_b, (unsigned long long)cmp_cap_b,
             (unsigned long)pd.dec_diag.errors);
  }

  /* 4. Sprawdzenie wyjścia I2S / pipe_out */
  if (pd.i2s_diag.wr_err_cnt > 0U || !pd.i2s_diag.is_enabled ||
      (pcm_cap_b > 0ULL && pcm_fill_b > (pcm_cap_b * 3ULL) / 4ULL &&
       !got_eos)) {
    ESP_LOGE(TAG,
             "  [WINOWAJCA 4: WYJSCIE I2S (ai2s / pipeline_out.c)] buf_pcm "
             "zapchany (%llu/%llu B) lub blad I2S (en=%d, wr_err=%lu).",
             (unsigned long long)pcm_fill_b, (unsigned long long)pcm_cap_b,
             pd.i2s_diag.is_enabled ? 1 : 0,
             (unsigned long)pd.i2s_diag.wr_err_cnt);
  }

  /* 5. Sprawdzenie zbyt wolnego transferu Wi-Fi bez rozłączenia (np. PCM) */
  if (td.sock_err_cnt == 0U && td.timeout_cnt == 0U && pd.pcm_underruns > 5U) {
    ESP_LOGE(TAG,
             "  [WINOWAJCA 5: PRZEPUSTOWOSC WI-FI / STOP-AND-WAIT] Brak bledow "
             "gniazda, ale predkosc sieci byla nizsza niz zuzycie DAC "
             "(max_rtt=%lu ms, pipe_udf=%lu).",
             (unsigned long)td.max_rtt_ms, (unsigned long)pd.pcm_underruns);
  }
}

typedef struct {
  const char *name;
  bool is_raw_pcm;
  adec_codec_t codec;
  ai2s_audio_cfg_t raw_cfg;
} test_track_t;

void app_main(void) {
  s_evts = xEventGroupCreate();
  configASSERT(s_evts != NULL);

  ESP_LOGI(TAG, "=== SymphonyESP Dokladny Test Diagnostyczny Potoku ===");

  /* ETAP 1: Test izolowany samego PSRAM abuf + I2S TX przed uruchomieniem Wi-Fi
   */
  run_isolated_i2s_psram_probe();

  /* ETAP 2: Pełny potok z telemetrią wszystkich 5 warstw */
  ESP_LOGI(TAG, "\n=== ETAP 2: Test pelnego potoku Wi-Fi -> TCP -> ABUF -> "
                "ADEC -> AI2S ===");
  if (!wifi_connect_blocking()) {
    ESP_LOGE(TAG, "Nie udalo sie polaczyc z Wi-Fi. Przerywam test.");
    return;
  }

  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 16U * 1024U,
      .connect_timeout_ms = 1000,
      .chunk_timeout_ms = 5000,
      .poll_step_ms = 5,
      .frame_align_bytes = 1,
  };
  configASSERT(asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp) == ASRC_TCP_OK);

  pipeline_cfg_t pcfg = {
      .i2s_cfg =
          {
              .port = I2S_NUM_0,
              .role = I2S_ROLE_MASTER,
              .is_tx = true,
              .audio_cfg =
                  {.rate = 48000, .bits = 16, .mode = 2, .frame_size = 4},
              .gpio_cfg = {.mclk_gpio = DAC_MCLK_GPIO,
                           .bclk_gpio = DAC_BCLK_GPIO,
                           .ws_gpio = DAC_WS_GPIO,
                           .dout_gpio = DAC_DOUT_GPIO,
                           .din_gpio = -1},
              .dma_cfg = {.dma_buf_count = 8,
                          .dma_buf_len = 480,
                          .auto_clear = true},
          },
      .cmp_buf_bytes = 512U * 1024U,
      .pcm_buf_bytes = 256U * 1024U,
      .prebuffer_bytes = 192U * 1024U,
      .event_cb = on_pipeline_event,
  };
  configASSERT(pipeline_create(&pcfg, &s_pipe) == PIPE_OK);
  configASSERT(pipeline_start(s_pipe) == PIPE_OK);

  const test_track_t tracks[] = {
      {.name = "1_MP3_44k1", .is_raw_pcm = false, .codec = ADEC_CODEC_MP3},
      {.name = "2_AAC_48k", .is_raw_pcm = false, .codec = ADEC_CODEC_AAC},
      {.name = "3_FLAC_96k24b", .is_raw_pcm = false, .codec = ADEC_CODEC_FLAC},
      {.name = "4_WAV_96k24b", .is_raw_pcm = false, .codec = ADEC_CODEC_WAV},
      {.name = "5_PCM_48k16b",
       .is_raw_pcm = true,
       .raw_cfg = {.rate = 48000, .bits = 16, .mode = 2, .frame_size = 4}},
  };

  const size_t num_tracks = sizeof(tracks) / sizeof(tracks[0]);
  for (size_t i = 0; i < num_tracks; i++) {
    ESP_LOGI(TAG, "\n--- Start utworu %u/%u: %s (%s:%d) ---", (unsigned)(i + 1),
             (unsigned)num_tracks, tracks[i].name, PC_SERVER_IP,
             PC_SERVER_PORT);

    xEventGroupClearBits(s_evts, PIPE_EVT_BIT_EOS | PIPE_EVT_BIT_ERR);
    asrc_tcp_reset_diag(s_tcp);
    (void)pipeline_reset_diag(s_pipe);

    configASSERT(asrc_tcp_set_target(s_tcp, PC_SERVER_IP, PC_SERVER_PORT, 0,
                                     0) == ASRC_TCP_OK);

    pipeline_src_cfg_t scfg = {0};
    if (tracks[i].is_raw_pcm) {
      atomic_store(&s_cur_rate, tracks[i].raw_cfg.rate);
      atomic_store(&s_cur_ch, tracks[i].raw_cfg.mode);
      atomic_store(&s_cur_bits, tracks[i].raw_cfg.bits);
      configASSERT(asrc_tcp_fill_raw_pcm_cfg(s_tcp, tracks[i].name,
                                             &tracks[i].raw_cfg,
                                             &scfg) == ASRC_TCP_OK);
    } else {
      atomic_store(&s_cur_rate, 0);
      atomic_store(&s_cur_ch, 0);
      atomic_store(&s_cur_bits, 0);
      configASSERT(asrc_tcp_fill_compressed_cfg(s_tcp, tracks[i].name,
                                                tracks[i].codec,
                                                &scfg) == ASRC_TCP_OK);
    }

    pipeline_diag_t pd_start = {0};
    (void)pipeline_get_diag(s_pipe, &pd_start);
    diag_baseline_t base = {
        .base_i2s_frames = pd_start.i2s_diag.wr_frames,
        .base_i2s_bytes = pd_start.i2s_diag.wr_bytes,
        .prev_rx_bytes = 0,
        .prev_dec_out_bytes = 0,
        .prev_i2s_bytes = 0,
        .last_sample_us = esp_timer_get_time(),
    };

    pipeline_err_t play_err = PIPE_ERR_FAIL;
    for (int attempt = 1; attempt <= 30; attempt++) {
      asrc_tcp_clear_abort(s_tcp);
      play_err = pipeline_cmd_play(s_pipe, &scfg);
      if (play_err == PIPE_OK) {
        break;
      }
      if (play_err == PIPE_ERR_TIMEOUT) {
        (void)pipeline_cmd_stop(s_pipe);
      }
      asrc_tcp_diag_t td_err = asrc_tcp_get_diag(s_tcp);
      ESP_LOGW(TAG,
               "Proba %d/30 nieudana (%s) | sock_err=%lu tmo=%lu — "
               "sprawdz czy audio_srv.py dziala na %s:%d",
               attempt, pipeline_err_to_str(play_err),
               (unsigned long)td_err.sock_err_cnt,
               (unsigned long)td_err.timeout_cnt, PC_SERVER_IP, PC_SERVER_PORT);
      vTaskDelay(pdMS_TO_TICKS(1000));
    }

    if (play_err != PIPE_OK) {
      ESP_LOGE(TAG,
               "Brak polaczenia z serwerem PC po 30 probach. Koncze test.");
      break;
    }

    bool finished = false;
    bool got_eos = false;
    for (int sec = 0; sec < 20; sec += 1) {
      EventBits_t b =
          xEventGroupWaitBits(s_evts, PIPE_EVT_BIT_EOS | PIPE_EVT_BIT_ERR,
                              pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
      print_full_stage_telemetry(tracks[i].name, &base);

      if ((b & PIPE_EVT_BIT_EOS) != 0U) {
        ESP_LOGI(TAG, "[OK] Utwor '%s' zakonczony (EOS).", tracks[i].name);
        finished = true;
        got_eos = true;
        break;
      }
      if ((b & PIPE_EVT_BIT_ERR) != 0U) {
        ESP_LOGE(TAG, "[FAIL] Blad podczas odtwarzania '%s'!", tracks[i].name);
        finished = true;
        break;
      }
    }

    if (!finished) {
      ESP_LOGE(TAG, "[TIMEOUT] Przekroczono czas odtwarzania '%s'!",
               tracks[i].name);
      asrc_tcp_abort(s_tcp);
      (void)pipeline_cmd_stop(s_pipe);
    }

    diagnose_bottleneck(tracks[i].name, tracks[i].is_raw_pcm, got_eos);
    vTaskDelay(pdMS_TO_TICKS(300));
  }

  ESP_LOGI(TAG, "\n=== Wszystkie 5 formatow przetestowane ===");
  (void)pipeline_cmd_stop(s_pipe);
  pipeline_destroy(s_pipe);
  asrc_tcp_deinit(s_tcp);
}
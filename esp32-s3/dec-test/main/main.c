#define TEST_WIFI_ENABLE 1

#include "abuf.h"
#include "adec.h"
#if TEST_WIFI_ENABLE
#include "wifi.h"
#endif
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <stdatomic.h>
#include <string.h>

/* ============================================================
 * Konfiguracja
 * ============================================================ */
#define TEST_WIFI_ENABLE 1
#define TEST_WIFI_SSID "INXS"
#define TEST_WIFI_PASS "Mystify"

/* ============================================================
 * WiFi (skopiowane z testów)
 * ============================================================ */
#if TEST_WIFI_ENABLE
static wifi_handle_storage_t g_wifi_storage;
static wifi_t g_wifi;
static EventGroupHandle_t g_wifi_ev;
#define WIFI_GOT_IP_BIT BIT0

static void wifi_on_event(void *ctx, wifi_evt_t evt,
                          const wifi_evt_data_t *data) {
  switch (evt) {
  case WIFI_EVT_GOT_IP:
    xEventGroupSetBits(g_wifi_ev, WIFI_GOT_IP_BIT);
    break;
  case WIFI_EVT_DISCONNECTED:
    xEventGroupClearBits(g_wifi_ev, WIFI_GOT_IP_BIT);
    break;
  default:
    break;
  }
}

static bool wifi_setup(void) {
  g_wifi_ev = xEventGroupCreate();
  if (!g_wifi_ev)
    return false;

  wifi_cfg_t cfg = {
      .mode = WIFI_MODE_STA,
      .ps = WIFI_PS_NONE,
      .max_retry = 5,
      .auto_reconnect = true,
      .on_event = wifi_on_event,
  };
  strncpy(cfg.ssid, TEST_WIFI_SSID, sizeof(cfg.ssid) - 1);
  strncpy(cfg.password, TEST_WIFI_PASS, sizeof(cfg.password) - 1);

  if (wifi_init(&g_wifi_storage, &cfg, &g_wifi) != WIFI_OK)
    return false;
  if (wifi_start(g_wifi) != WIFI_OK)
    return false;

  EventBits_t bits = xEventGroupWaitBits(g_wifi_ev, WIFI_GOT_IP_BIT, pdFALSE,
                                         pdTRUE, pdMS_TO_TICKS(15000));
  if (!(bits & WIFI_GOT_IP_BIT))
    return false;

  char ip[16];
  wifi_get_ip(g_wifi, ip, sizeof(ip));
  ESP_LOGI("test", "wifi ready, IP=%s", ip);
  return true;
}

static void wifi_teardown(void) {
  if (g_wifi) {
    wifi_stop(g_wifi);
    wifi_destroy(g_wifi);
    g_wifi = NULL;
  }
  if (g_wifi_ev) {
    vEventGroupDelete(g_wifi_ev);
    g_wifi_ev = NULL;
  }
}
#endif

/* ============================================================
 * Generator plików WAV (uniwersalny dla 16, 24 i 32 bitów)
 * ============================================================ */
#define WAV_FRAMES 1000
#define WAV_CHANNELS 2

static void write_le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void write_le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static size_t get_wav_file_size(uint16_t bits) {
  return 44 + (WAV_FRAMES * WAV_CHANNELS * (bits / 8));
}

static void make_wav(uint8_t *buf, uint16_t bits) {
  size_t file_size = get_wav_file_size(bits);
  size_t data_size = file_size - 44;

  memcpy(buf + 0, "RIFF", 4);
  write_le32(buf + 4, file_size - 8);
  memcpy(buf + 8, "WAVE", 4);

  memcpy(buf + 12, "fmt ", 4);
  write_le32(buf + 16, 16); // fmt chunk size
  write_le16(buf + 20, 1);  // PCM
  write_le16(buf + 22, WAV_CHANNELS);
  write_le32(buf + 24, 44100);
  write_le32(buf + 28, 44100 * WAV_CHANNELS * (bits / 8));
  write_le16(buf + 32, WAV_CHANNELS * (bits / 8));
  write_le16(buf + 34, bits);

  memcpy(buf + 36, "data", 4);
  write_le32(buf + 40, data_size);

  uint8_t *data = buf + 44;
  int bytes_per_sample = bits / 8;

  for (int i = 0; i < WAV_FRAMES; i++) {
    uint8_t *frame = data + (i * WAV_CHANNELS * bytes_per_sample);

    if (bits == 16) {
      // L: 0x1122, R: 0x3344 (w pamięci LE: 22 11 44 33)
      frame[0] = 0x22;
      frame[1] = 0x11;
      frame[2] = 0x44;
      frame[3] = 0x33;
    } else if (bits == 24) {
      // L: 0x112233, R: 0x445566 (w pamięci LE: 33 22 11 66 55 44)
      frame[0] = 0x33;
      frame[1] = 0x22;
      frame[2] = 0x11;
      frame[3] = 0x66;
      frame[4] = 0x55;
      frame[5] = 0x44;
    } else if (bits == 32) {
      // L: 0x11223344, R: 0x55667788 (w pamięci LE: 44 33 22 11 88 77 66 55)
      frame[0] = 0x44;
      frame[1] = 0x33;
      frame[2] = 0x22;
      frame[3] = 0x11;
      frame[4] = 0x88;
      frame[5] = 0x77;
      frame[6] = 0x66;
      frame[7] = 0x55;
    }
  }
}

/* ============================================================
 * Kontekst testu
 * ============================================================ */
typedef struct {
  abuf_t buf_cmp;
  abuf_t buf_pcm;
  uint16_t bits;
  _Atomic bool producer_done;
  _Atomic bool consumer_done;
  _Atomic bool format_changed;
  _Atomic uint32_t total_pcm_bytes;
} test_ctx_t;

/* ============================================================
 * Task 1: Źródło (Producent)
 * ============================================================ */
static void producer_task(void *arg) {
  test_ctx_t *c = arg;
  size_t file_size = get_wav_file_size(c->bits);

  uint8_t *wav_buf = heap_caps_malloc(file_size, MALLOC_CAP_INTERNAL);
  if (!wav_buf) {
    atomic_store(&c->producer_done, true);
    vTaskDelete(NULL);
    return;
  }
  make_wav(wav_buf, c->bits);

  size_t written = 0;
  while (written < file_size) {
    void *dst;
    size_t n;
    abuf_write_acquire(c->buf_cmp, &dst, file_size - written, &n);
    if (n == 0) {
      abuf_wait_space(c->buf_cmp, 10);
      continue;
    }
    memcpy(dst, wav_buf + written, n);
    abuf_write_commit(c->buf_cmp, n);
    written += n;
  }

  heap_caps_free(wav_buf);
  atomic_store(&c->producer_done, true);
  vTaskDelete(NULL);
}

/* ============================================================
 * Task 2: Dekoder (Konsument)
 * ============================================================ */
static void decoder_task(void *arg) {
  test_ctx_t *c = arg;
  adec_cfg_t dec_cfg = {.codec = ADEC_CODEC_WAV};
  adec_t dec;

  if (adec_create(&dec_cfg, &dec) != ADEC_OK) {
    atomic_store(&c->consumer_done, true);
    vTaskDelete(NULL);
    return;
  }

  uint32_t total_bytes = 0;

  while (true) {
    bool is_eos = false;

    // Sprawdź, czy producent skończył
    if (atomic_load(&c->producer_done)) {
      size_t fill;
      abuf_fill(c->buf_cmp, &fill);
      if (fill == 0)
        break;
      if (fill <= 4096)
        is_eos = true; // Ostatnia paczka - wymuś eos
    }

    void *in_ptr;
    size_t in_len;
    abuf_read_acquire(c->buf_cmp, &in_ptr, 4096, &in_len);
    if (in_len == 0) {
      abuf_wait_data(c->buf_cmp, 10);
      continue;
    }

    void *out_ptr;
    size_t out_cap;
    abuf_write_acquire(c->buf_pcm, &out_ptr, 8192, &out_cap);
    if (out_cap < 8192) {
      abuf_wait_space(c->buf_pcm, 10);
      continue;
    }

    size_t consumed, produced;
    adec_info_t new_info;
    adec_err_t err = adec_decode(dec, in_ptr, in_len, is_eos, &consumed,
                                 out_ptr, out_cap, &produced, &new_info);

    abuf_read_release(c->buf_cmp, consumed);
    abuf_write_commit(c->buf_pcm, produced);

    if (err == ADEC_ERR_FORMAT_CHANGED) {
      atomic_store(&c->format_changed, true);
    } else if (err == ADEC_ERR_NO_SPACE) {
      continue;
    } else if (err != ADEC_OK) {
      break;
    }

    if (produced > 0)
      total_bytes += produced;
  }

  atomic_store(&c->total_pcm_bytes, total_bytes);
  adec_destroy(dec);
  atomic_store(&c->consumer_done, true);
  vTaskDelete(NULL);
}

/* ============================================================
 * Główny Runner Testu
 * ============================================================ */
static bool run_wav_test(uint16_t bits) {
  ESP_LOGI("test", "--- Test adec: WAV %u-bit ---", bits);

  test_ctx_t ctx = {0};
  ctx.bits = bits;

  abuf_cfg_t cfg_cmp = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 8192, .frame_size = 1};
  // PCM frame_size = 8 (32-bit stereo), nawet dla 16-bit, bo testujemy
  // maksymalne moce
  abuf_cfg_t cfg_pcm = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 16384, .frame_size = 8};
  abuf_create(&cfg_cmp, &ctx.buf_cmp);
  abuf_create(&cfg_pcm, &ctx.buf_pcm);

  xTaskCreatePinnedToCore(producer_task, "src_task", 2048, &ctx, 5, NULL, 0);
  xTaskCreatePinnedToCore(decoder_task, "dec_task", 4096, &ctx, 5, NULL, 1);

  while (!atomic_load(&ctx.producer_done) || !atomic_load(&ctx.consumer_done)) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  // Weryfikacja bajtów
  void *pcm_ptr;
  size_t pcm_len;
  abuf_read_acquire(ctx.buf_pcm, &pcm_ptr, 8000, &pcm_len);

  bool padding_ok = false;
  uint32_t expected_bytes = 0;

  if (pcm_len >= 8) {
    uint8_t *p = (uint8_t *)pcm_ptr;

    if (bits == 16) {
      // Wejście 16-bit, wyjście 16-bit (bez konwersji)
      // Oczekujemy: L=0x1122, R=0x3344 (LE: 22 11 44 33)
      padding_ok =
          (p[0] == 0x22 && p[1] == 0x11 && p[2] == 0x44 && p[3] == 0x33);
      expected_bytes = WAV_FRAMES * 4; // 16-bit stereo = 4B/ramkę
    } else if (bits == 24) {
      // Wejście 24-bit, wyjście 32-bit (konwersja)
      // Oczekujemy: L=0x112233 -> 0x11223300 (LE: 00 33 22 11)
      padding_ok =
          (p[0] == 0x00 && p[1] == 0x33 && p[2] == 0x22 && p[3] == 0x11);
      expected_bytes = WAV_FRAMES * 8; // 32-bit stereo = 8B/ramkę
    } else if (bits == 32) {
      // Wejście 32-bit, wyjście 32-bit (bez konwersji)
      // Oczekujemy: L=0x11223344 (LE: 44 33 22 11)
      padding_ok =
          (p[0] == 0x44 && p[1] == 0x33 && p[2] == 0x22 && p[3] == 0x11);
      expected_bytes = WAV_FRAMES * 8; // 32-bit stereo = 8B/ramkę
    }
  }
  abuf_read_release(ctx.buf_pcm, pcm_len);

  bool size_ok = (atomic_load(&ctx.total_pcm_bytes) == expected_bytes);

  ESP_LOGI(
      "test",
      "Wyniki %u-bit: format_changed=%d, bytes=%u (oczekiwano %u), padding=%s",
      bits, atomic_load(&ctx.format_changed), atomic_load(&ctx.total_pcm_bytes),
      expected_bytes, (padding_ok && size_ok) ? "PASS" : "FAIL");

  abuf_destroy(ctx.buf_cmp);
  abuf_destroy(ctx.buf_pcm);

  return (atomic_load(&ctx.format_changed) && size_ok && padding_ok);
}

void app_main(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  ESP_LOGI("test", "=== adec test suite ===");
  adec_init();

#if TEST_WIFI_ENABLE
  wifi_setup();
#endif

  bool all = true;
  all &= run_wav_test(16);
  all &= run_wav_test(24);
  all &= run_wav_test(32);

  ESP_LOGI("test", "=== SUMMARY: %s ===", all ? "ALL PASS" : "SOME FAILED");

#if TEST_WIFI_ENABLE
  wifi_teardown();
#endif
}
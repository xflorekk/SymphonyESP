#define TEST_WIFI_ENABLE 1
#include "abuf.h"
#if TEST_WIFI_ENABLE
#include "wifi.h"
#endif
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h> /* dla esp_get_free_heap_size */
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <stdatomic.h>
#include <string.h>

/* ============================================================
 * Konfiguracja — WYPEŁNIJ PRZED TESTEM
 * ============================================================ */

#define TEST_WIFI_SSID "Midnight Oil"
#define TEST_WIFI_PASS "Put Down That Weapon"

#define TEST_PATTERN_TAG 0xA5A5A5A5u

/* ============================================================
 * Pomocnicza diagnostyka sterty (Heap)
 * ============================================================ */
static void log_heap(const char *tag) {
  ESP_LOGI("test", "[%s] heap: int_free=%u int_largest=%u psram_free=%u", tag,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/* ============================================================
 * WiFi (opcjonalnie - bez zmian)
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
    ESP_LOGW("test", "wifi disconnected reason=%d", data->reason);
    xEventGroupClearBits(g_wifi_ev, WIFI_GOT_IP_BIT);
    break;
  case WIFI_EVT_CONNECTED:
    ESP_LOGI("test", "wifi connected");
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
 * Kontekst testu
 * ============================================================ */
typedef struct {
  abuf_t buf;
  uint32_t frame_size;
  uint32_t frames_total;
  uint32_t block_bytes;

  _Atomic uint32_t producer_seq;
  _Atomic uint32_t errors;
  _Atomic bool producer_done;
  _Atomic bool consumer_done;
  _Atomic uint32_t err_expected, err_got_seq, err_got_tag;
} test_ctx_t;

/* Wzorce ramek - bez zmian */
static void write_frame(uint8_t *p, uint32_t fs, uint32_t seq, uint32_t tag) {
  if (fs >= 8) {
    uint64_t v = (uint64_t)seq | ((uint64_t)tag << 32);
    memcpy(p, &v, 8);
    for (uint32_t i = 8; i < fs; i++)
      p[i] = 0;
  } else if (fs == 6) {
    uint16_t tag16 = (uint16_t)(tag & 0xFFFF);
    memcpy(p, &seq, 4);
    memcpy(p + 4, &tag16, 2);
  } else if (fs >= 4) {
    memcpy(p, &seq, 4);
    for (uint32_t i = 4; i < fs; i++)
      p[i] = 0;
  }
}

static bool verify_frame(const uint8_t *p, uint32_t fs, uint32_t exp_seq,
                         uint32_t exp_tag, uint32_t *out_seq,
                         uint32_t *out_tag) {
  if (fs >= 8) {
    uint64_t v;
    memcpy(&v, p, 8);
    *out_seq = (uint32_t)v;
    *out_tag = (uint32_t)(v >> 32);
    return (*out_seq == exp_seq && *out_tag == exp_tag);
  } else if (fs == 6) {
    uint16_t t16;
    memcpy(out_seq, p, 4);
    memcpy(&t16, p + 4, 2);
    *out_tag = t16;
    return (*out_seq == exp_seq && t16 == (uint16_t)(exp_tag & 0xFFFF));
  } else if (fs >= 4) {
    memcpy(out_seq, p, 4);
    *out_tag = 0;
    return (*out_seq == exp_seq);
  }
  return false;
}

/* Taski - bez zmian (używają reinitowanych parametrów z ctx) */
static void producer_task(void *arg) {
  test_ctx_t *c = arg;
  uint32_t seq = 0;
  while (seq < c->frames_total) {
    uint32_t block_frames = c->block_bytes / c->frame_size;
    if (seq + block_frames > c->frames_total)
      block_frames = c->frames_total - seq;

    uint32_t written_frames = 0;
    while (written_frames < block_frames) {
      void *dst;
      size_t got = 0;
      size_t want = (block_frames - written_frames) * c->frame_size;
      abuf_write_acquire(c->buf, &dst, want, &got);
      if (got == 0) {
        abuf_wait_space(c->buf, 100);
        continue;
      }
      uint32_t frames = got / c->frame_size;
      uint8_t *p = dst;
      for (uint32_t i = 0; i < frames; i++)
        write_frame(p + i * c->frame_size, c->frame_size,
                    seq + written_frames + i, TEST_PATTERN_TAG);
      abuf_write_commit(c->buf, got);
      written_frames += frames;
    }
    seq += written_frames;
    atomic_store(&c->producer_seq, seq);
  }
  atomic_store(&c->producer_done, true);
  vTaskDelete(NULL);
}

static void consumer_task(void *arg) {
  test_ctx_t *c = arg;
  uint32_t expected = 0, errors = 0;
  while (true) {
    if (atomic_load(&c->producer_done) && expected >= c->frames_total)
      break;
    if (expected >= c->frames_total)
      break;

    uint32_t block_frames = c->block_bytes / c->frame_size;
    if (expected + block_frames > c->frames_total)
      block_frames = c->frames_total - expected;

    uint32_t read_frames = 0;
    while (read_frames < block_frames) {
      void *src;
      size_t got = 0;
      size_t want = (block_frames - read_frames) * c->frame_size;
      abuf_read_acquire(c->buf, &src, want, &got);
      if (got == 0) {
        if (atomic_load(&c->producer_done)) {
          size_t fill;
          abuf_fill(c->buf, &fill);
          if (fill == 0)
            break;
        }
        abuf_wait_data(c->buf, 100);
        continue;
      }
      uint32_t frames = got / c->frame_size;
      uint8_t *p = src;
      for (uint32_t i = 0; i < frames; i++) {
        uint32_t gs, gt;
        if (!verify_frame(p + i * c->frame_size, c->frame_size,
                          expected + read_frames + i, TEST_PATTERN_TAG, &gs,
                          &gt)) {
          errors++;
          if (errors == 1) {
            atomic_store(&c->err_expected, expected + read_frames + i);
            atomic_store(&c->err_got_seq, gs);
            atomic_store(&c->err_got_tag, gt);
          }
        }
      }
      abuf_read_release(c->buf, got);
      read_frames += frames;
    }
    expected += read_frames;
  }
  atomic_store(&c->errors, errors);
  atomic_store(&c->consumer_done, true);
  vTaskDelete(NULL);
}

/* Runner - bez zmian */
static bool run_test(const char *name, test_ctx_t *c) {
  atomic_store(&c->producer_seq, 0);
  atomic_store(&c->errors, 0);
  atomic_store(&c->producer_done, false);
  atomic_store(&c->consumer_done, false);

  int64_t t0 = esp_timer_get_time();
  xTaskCreatePinnedToCore(producer_task, "prod", 4096, c, 5, NULL, 0);
  xTaskCreatePinnedToCore(consumer_task, "cons", 4096, c, 5, NULL, 1);

  while (!atomic_load(&c->producer_done) || !atomic_load(&c->consumer_done)) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  int64_t dt_us = esp_timer_get_time() - t0;

  abuf_diag_t d;
  abuf_get_diag(c->buf, &d);
  uint32_t errs = atomic_load(&c->errors);
  double mb = (double)d.fr_read * d.fr_size / (1024.0 * 1024.0);
  double mbps = mb / ((double)dt_us / 1e6);

  bool pass = (errs == 0 && d.fr_read == c->frames_total);
  ESP_LOGI("test", "[%s] %s frames=%u/%u errors=%u time=%lldms rate=%.2fMB/s",
           name, pass ? "PASS" : "FAIL", (unsigned)d.fr_read,
           (unsigned)c->frames_total, (unsigned)errs, (long long)(dt_us / 1000),
           mbps);
  return pass;
}

/* ============================================================
 * NOWY TEST: abuf_reinit i sprawdzanie wycieków pamięci
 * ============================================================ */
static bool t_reinit_flow(void) {
  ESP_LOGI("test", "--- Test abuf_reinit ---");

  // 1. Tworzymy bufor z zapasem 64 KB (frame_size = 8)
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 64 * 1024, .frame_size = 8};
  abuf_t b;
  if (abuf_create(&cfg, &b) != ABUF_OK)
    return false;
  log_heap("CREATE_64K_fs8");

  // 2. Odpalamy test dla 8 bajtów (32-bit stereo)
  test_ctx_t c = {
      .buf = b, .frame_size = 8, .frames_total = 500000, .block_bytes = 4096};
  if (!run_test("reinit_init_fs8", &c))
    return false;

  // 3. Reinicjalizacja do frame_size = 4 (16-bit stereo)
  // UWAGA: wywołujemy to, gdy taski są uśpione (po run_test)
  abuf_cfg_t cfg_16bit = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 64 * 1024, .frame_size = 4};
  if (abuf_reinit(b, &cfg_16bit) != ABUF_OK) {
    ESP_LOGE("test", "reinit to fs4 failed");
    return false;
  }
  log_heap("REINIT_fs4");

  // 4. Sprawdzamy, czy parametry się zmieniły
  uint32_t current_fs;
  abuf_frame_size(b, &current_fs);
  if (current_fs != 4) {
    ESP_LOGE("test", "frame_size po reinit to %u, oczekiwano 4",
             (unsigned)current_fs);
    return false;
  }

  // 5. Odpalamy test dla 4 bajtów
  c.frame_size = 4;
  c.frames_total = 1000000; // Więcej ramek, bo są mniejsze
  if (!run_test("reinit_replay_fs4", &c))
    return false;

  // 6. Test błędu: próba reinicjalizacji na większy rozmiar niż zaalokowano (64
  // KB)
  abuf_cfg_t cfg_too_big = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 128 * 1024, .frame_size = 8};
  abuf_err_t err = abuf_reinit(b, &cfg_too_big);
  if (err != ABUF_ERR_NO_MEM) {
    ESP_LOGE("test", "reinit na zbyt duzy bufor zwrocil %d, oczekiwano NO_MEM",
             err);
    return false;
  }
  log_heap("REINIT_TOO_BIG_FAILED");

  abuf_destroy(b);
  log_heap("DESTROY");
  return true;
}

/* Stare testy... */
static bool t_endurance_wifi(void) {
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 64 * 1024, .frame_size = 8};
  abuf_t b;
  abuf_create(&cfg, &b);
  test_ctx_t c = {
      .buf = b, .frame_size = 8, .frames_total = 2000000, .block_bytes = 4096};
  bool ok = run_test("endurance_2M_wifi", &c);
  abuf_destroy(b);
  return ok;
}

static bool t_block(const char *name, uint32_t bs) {
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 64 * 1024, .frame_size = 8};
  abuf_t b;
  abuf_create(&cfg, &b);
  test_ctx_t c = {
      .buf = b, .frame_size = 8, .frames_total = 500000, .block_bytes = bs};
  bool ok = run_test(name, &c);
  abuf_destroy(b);
  return ok;
}

static bool t_frame_6(void) {
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 64 * 1024, .frame_size = 6};
  abuf_t b;
  abuf_create(&cfg, &b);
  test_ctx_t c = {
      .buf = b, .frame_size = 6, .frames_total = 1000000, .block_bytes = 8192};
  bool ok = run_test("frame_6B_24bit", &c);
  abuf_destroy(b);
  return ok;
}

static bool t_slow_consumer(void) {
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 32 * 1024, .frame_size = 8};
  abuf_t b;
  abuf_create(&cfg, &b);
  test_ctx_t c = {
      .buf = b, .frame_size = 8, .frames_total = 100000, .block_bytes = 4096};
  bool ok = run_test("slow_consumer", &c);
  abuf_destroy(b);
  return ok;
}

void app_main(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  ESP_LOGI("test", "=== abuf test suite ===");
  log_heap("BOOT");

#if TEST_WIFI_ENABLE
  bool wifi_ok = wifi_setup();
  if (!wifi_ok)
    ESP_LOGE("test", "WiFi failed - continuing WITHOUT WiFi");
#endif

  bool all = true;
  all &= t_reinit_flow(); // <-- NOWY TEST
  all &= t_endurance_wifi();
  all &= t_block("block_16K", 16 * 1024);
  all &= t_block("block_32K", 32 * 1024);
  all &= t_frame_6();
  all &= t_slow_consumer();

  ESP_LOGI("test", "=== SUMMARY: %s ===", all ? "ALL PASS" : "SOME FAILED");

#if TEST_WIFI_ENABLE
  if (wifi_ok)
    wifi_teardown();
#endif
  log_heap("END");
}
#include "pipeline.h"
#include "unity.h"

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Bezpieczne piny GPIO dla ESP32-S3 (zgodne z ai2s_test.c) */
#define TEST_PIPE_I2S_PORT I2S_NUM_0
#define TEST_PIPE_I2S_MCLK 4
#define TEST_PIPE_I2S_BCLK 5
#define TEST_PIPE_I2S_WS 6
#define TEST_PIPE_I2S_DOUT 7
#define TEST_PIPE_I2S_DIN -1

/* ====================================================================
 * Typy pomocnicze testów (mock źródła i śledzenie zdarzeń)
 * ==================================================================== */

typedef struct {
  const uint8_t *data;
  size_t size;
  size_t offset;
  size_t chunk_size;
  size_t fail_at_offset; /* 0 = brak symulowanego błędu odczytu */
  bool open_should_fail;
  bool loop_after_header; /* true = strumień ciągły po 44-bajtowym nagłówku */
  _Atomic uint32_t open_cnt;
  _Atomic uint32_t read_cnt;
  _Atomic uint32_t close_cnt;
} test_mem_src_t;

typedef struct {
  _Atomic bool got_buffering;
  _Atomic bool got_running;
  _Atomic bool got_paused;
  _Atomic bool got_format_changed;
  _Atomic bool got_eos;
  _Atomic bool got_error;
  _Atomic uint32_t state_change_cnt;
  _Atomic uint32_t fmt_change_cnt;
  adec_info_t last_info;
  pipeline_err_t last_err;
} test_evt_tracker_t;

/* ====================================================================
 * Zasoby statyczne testów (odporne na longjmp Unity w tearDown)
 * ==================================================================== */

static pipeline_t s_active_pipe = NULL;
static uint8_t *s_active_buf1 = NULL;
static uint8_t *s_active_buf2 = NULL;

static test_evt_tracker_t s_tr;
static test_mem_src_t s_src1;
static test_mem_src_t s_src2;

static size_t s_heap_internal_before = 0;
static size_t s_heap_psram_before = 0;
static bool s_first_test_completed = false;
static bool s_is_pipe_test = false;

static uint8_t *test_alloc_psram(size_t bytes, uint8_t **slot) {
  uint8_t *ptr = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (slot) {
    *slot = ptr;
  }
  return ptr;
}

static void test_free_psram(uint8_t **slot) {
  if (slot && *slot) {
    heap_caps_free(*slot);
    *slot = NULL;
  }
}

static void test_cleanup_pipeline(pipeline_t *p_ptr) {
  pipeline_t p = p_ptr ? *p_ptr : s_active_pipe;
  if (!p) {
    return;
  }

  if (pipeline_get_state(p) != PIPE_STATE_STOPPED) {
    pipeline_stop(p);
  }
  pipeline_destroy(p);

  if (p_ptr) {
    *p_ptr = NULL;
  }
  s_active_pipe = NULL;
}

void setUp(void) {
  s_is_pipe_test = false;
  s_active_pipe = NULL;
  s_active_buf1 = NULL;
  s_active_buf2 = NULL;

  memset(&s_tr, 0, sizeof(s_tr));
  memset(&s_src1, 0, sizeof(s_src1));
  memset(&s_src2, 0, sizeof(s_src2));

  vTaskDelay(pdMS_TO_TICKS(10));

  s_heap_internal_before =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  s_heap_psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
}

void tearDown(void) {
  bool run_heap_check = s_is_pipe_test;

  /* 1. Bezpieczne zatrzymanie, zaparkowanie i usunięcie wszystkich 4 tasków */
  test_cleanup_pipeline(NULL);

  /* 2. Zwolnienie testowych buforów PSRAM */
  test_free_psram(&s_active_buf1);
  test_free_psram(&s_active_buf2);

  /* 3. Czas dla Idle0 i Idle1 na zwolnienie TCB po vTaskDelete(NULL) */
  vTaskDelay(pdMS_TO_TICKS(25));

  if (!run_heap_check) {
    return;
  }

  /* 4. Pomiar sterty po teście pipeline */
  size_t internal_after =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  size_t psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  size_t min_internal =
      heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

  int32_t diff_internal =
      (int32_t)internal_after - (int32_t)s_heap_internal_before;
  int32_t diff_psram = (int32_t)psram_after - (int32_t)s_heap_psram_before;

  printf("[HEAP] Internal: %u -> %u B (delta %+" PRId32
         " B, min_free=%u B) | PSRAM: %u -> %u B (delta %+" PRId32 " B)\n",
         (unsigned)s_heap_internal_before, (unsigned)internal_after,
         diff_internal, (unsigned)min_internal, (unsigned)s_heap_psram_before,
         (unsigned)psram_after, diff_psram);

  TEST_ASSERT_EQUAL_UINT32_MESSAGE((uint32_t)s_heap_psram_before,
                                   (uint32_t)psram_after,
                                   "Wykryto wyciek pamieci PSRAM!");

  size_t allowed_internal_drop = s_first_test_completed ? 0U : 512U;
  s_first_test_completed = true;

  if (internal_after + allowed_internal_drop < s_heap_internal_before) {
    TEST_FAIL_MESSAGE("Wykryto wyciek pamieci internal SRAM!");
  }
}

/* ====================================================================
 * Helpery testowe: generator WAV, diagnostyka i oczekiwanie na stan
 * ==================================================================== */

static void print_pipe_diag(pipeline_t p, const char *ctx_label) {
  if (!p) {
    return;
  }
  pipeline_diag_t d = {0};
  pipeline_get_diag(p, &d);
  printf("[DIAG:%s] state=%s tracks=%" PRIu32 " eos=%" PRIu32
         " cmp_fill=%" PRIu32 " pcm_fill=%" PRIu32 " dec_in=%" PRIu64
         " dec_out=%" PRIu64 " dec_frames=%" PRIu32 " dec_err=%" PRIu32
         " i2s_en=%d i2s_wr=%" PRIu32 " i2s_err=%" PRIu32 " underrun=%" PRIu32
         "\n",
         ctx_label ? ctx_label : "?", pipeline_state_to_str(d.state),
         d.tracks_played, d.eos_cnt, d.buf_cmp_diag.fr_fill,
         d.buf_pcm_diag.fr_fill, d.dec_diag.bytes_in, d.dec_diag.bytes_out,
         d.dec_diag.frames_decoded, d.dec_err_cnt, (int)d.i2s_diag.is_enabled,
         d.i2s_diag.wr_bytes, d.i2s_diag.wr_err_cnt, d.pcm_underruns);
}

static void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFU);
  p[1] = (uint8_t)((v >> 8) & 0xFFU);
  p[2] = (uint8_t)((v >> 16) & 0xFFU);
  p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/**
 * @brief Tworzy kompletny strumień RIFF/WAVE PCM w zadanym buforze.
 */
static size_t build_wav_stream(uint8_t *dst, size_t dst_cap, uint32_t rate,
                               uint16_t channels, uint16_t bits,
                               uint32_t num_frames) {
  uint16_t bytes_per_sample = bits / 8U;
  uint16_t block_align = channels * bytes_per_sample;
  uint32_t data_bytes = num_frames * block_align;
  size_t total_bytes = 44U + data_bytes;

  if (!dst || dst_cap < total_bytes) {
    return 0;
  }

  memcpy(dst + 0, "RIFF", 4);
  write_le32(dst + 4, 36U + data_bytes);
  memcpy(dst + 8, "WAVE", 4);
  memcpy(dst + 12, "fmt ", 4);
  write_le32(dst + 16, 16U); /* Rozmiar podnagłówka PCM */
  write_le16(dst + 20, 1U);  /* Format 1 = PCM */
  write_le16(dst + 22, channels);
  write_le32(dst + 24, rate);
  write_le32(dst + 28, rate * block_align);
  write_le16(dst + 32, block_align);
  write_le16(dst + 34, bits);
  memcpy(dst + 36, "data", 4);
  write_le32(dst + 40, data_bytes);

  /* Wypełniamy danymi testowymi (niezerowymi, bezpiecznymi dla słuchu) */
  for (uint32_t i = 0; i < data_bytes; i++) {
    dst[44U + i] = (uint8_t)((i & 0x0FU) + 1U);
  }

  return total_bytes;
}

static bool test_src_open(void *ctx) {
  test_mem_src_t *s = (test_mem_src_t *)ctx;
  atomic_fetch_add(&s->open_cnt, 1U);
  if (s->open_should_fail) {
    return false;
  }
  s->offset = 0;
  return true;
}

static bool test_src_read(void *ctx, void *dst, size_t max_bytes,
                          size_t *out_bytes, bool *eos) {
  test_mem_src_t *s = (test_mem_src_t *)ctx;
  atomic_fetch_add(&s->read_cnt, 1U);
  *out_bytes = 0;
  *eos = false;

  if (s->fail_at_offset > 0U && s->offset >= s->fail_at_offset) {
    return false;
  }

  if (s->offset >= s->size) {
    if (s->loop_after_header && s->size > 44U) {
      s->offset = 44U;
      vTaskDelay(pdMS_TO_TICKS(2));
    } else {
      *eos = true;
      return true;
    }
  }

  size_t rem = s->size - s->offset;
  size_t to_copy = rem;
  if (s->chunk_size > 0U && to_copy > s->chunk_size) {
    to_copy = s->chunk_size;
  }
  if (to_copy > max_bytes) {
    to_copy = max_bytes;
  }

  memcpy(dst, s->data + s->offset, to_copy);
  s->offset += to_copy;
  *out_bytes = to_copy;

  if (s->offset >= s->size && !s->loop_after_header) {
    *eos = true;
  }

  return true;
}

static void test_src_close(void *ctx) {
  test_mem_src_t *s = (test_mem_src_t *)ctx;
  atomic_fetch_add(&s->close_cnt, 1U);
}

static const pipeline_src_ops_t s_test_src_ops = {
    .open = test_src_open,
    .read = test_src_read,
    .close = test_src_close,
};

static void test_event_cb(const pipeline_event_t *evt, void *user_ctx) {
  test_evt_tracker_t *tr = (test_evt_tracker_t *)user_ctx;
  if (!tr || !evt) {
    return;
  }

  switch (evt->type) {
  case PIPE_EVT_STATE_CHANGED:
    atomic_fetch_add(&tr->state_change_cnt, 1U);
    if (evt->state == PIPE_STATE_BUFFERING) {
      atomic_store(&tr->got_buffering, true);
    } else if (evt->state == PIPE_STATE_RUNNING) {
      tr->last_info = evt->info;
      atomic_store(&tr->got_running, true);
    } else if (evt->state == PIPE_STATE_PAUSED) {
      atomic_store(&tr->got_paused, true);
    }
    break;
  case PIPE_EVT_FORMAT_CHANGED:
    tr->last_info = evt->info;
    atomic_fetch_add(&tr->fmt_change_cnt, 1U);
    atomic_store(&tr->got_format_changed, true);
    break;
  case PIPE_EVT_EOS:
    atomic_store(&tr->got_eos, true);
    break;
  case PIPE_EVT_ERROR:
    tr->last_err = evt->err;
    atomic_store(&tr->got_error, true);
    break;
  }
}

static bool wait_flag_true(const _Atomic bool *flag, uint32_t timeout_ms) {
  TickType_t start = xTaskGetTickCount();
  TickType_t limit = pdMS_TO_TICKS(timeout_ms);
  while (!atomic_load(flag)) {
    if ((xTaskGetTickCount() - start) >= limit) {
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return true;
}

static bool wait_state_eq(pipeline_t p, pipeline_state_t expected,
                          uint32_t timeout_ms) {
  TickType_t start = xTaskGetTickCount();
  TickType_t limit = pdMS_TO_TICKS(timeout_ms);
  while (pipeline_get_state(p) != expected) {
    if ((xTaskGetTickCount() - start) >= limit) {
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return true;
}

static pipeline_cfg_t make_default_pipe_cfg(test_evt_tracker_t *tr) {
  s_is_pipe_test = true;
  pipeline_cfg_t cfg = {
      .i2s_cfg =
          {
              .port = TEST_PIPE_I2S_PORT,
              .role = I2S_ROLE_MASTER,
              .is_tx = true,
              .audio_cfg =
                  {.rate = 44100, .bits = 16, .mode = 2, .frame_size = 4},
              .gpio_cfg = {.mclk_gpio = TEST_PIPE_I2S_MCLK,
                           .bclk_gpio = TEST_PIPE_I2S_BCLK,
                           .ws_gpio = TEST_PIPE_I2S_WS,
                           .dout_gpio = TEST_PIPE_I2S_DOUT,
                           .din_gpio = TEST_PIPE_I2S_DIN},
              .dma_cfg = {.dma_buf_count = 4,
                          .dma_buf_len = 256,
                          .auto_clear = true},
          },
      .cmp_buf_bytes = 64U * 1024U,
      .pcm_buf_bytes = 128U * 1024U,
      .prebuffer_bytes = 2U * 1024U,
      .event_cb = test_event_cb,
      .event_user_ctx = tr,
  };
  return cfg;
}

/* ====================================================================
 * 1. WALIDACJA ARGUMENTÓW, CYKL ŻYCIA I OCHRONA STATYCZNYCH TASKÓW
 * ==================================================================== */
TEST_CASE("pipeline: walidacja argumentow, cykl zycia i ochrona pojedynczej "
          "instancji",
          "[pipeline]") {
  pipeline_t p = (pipeline_t)0x1234;

  TEST_ASSERT_EQUAL(PIPE_ERR_INVALID_ARG, pipeline_create(NULL, &p));
  TEST_ASSERT_NULL(p);

  pipeline_cfg_t cfg = make_default_pipe_cfg(NULL);
  TEST_ASSERT_EQUAL(PIPE_ERR_INVALID_ARG, pipeline_create(&cfg, NULL));

  /* Błędna konfiguracja I2S (rate == 0) */
  pipeline_cfg_t bad_cfg = cfg;
  bad_cfg.i2s_cfg.audio_cfg.rate = 0;
  TEST_ASSERT_EQUAL(PIPE_ERR_INVALID_ARG, pipeline_create(&bad_cfg, &p));
  TEST_ASSERT_NULL(p);

  /* Poprawne utworzenie pierwszej instancji */
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  TEST_ASSERT_NOT_NULL(p);
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_STATE_STOPPED, pipeline_get_state(p));

  /* Próba utworzenia drugiej instancji musi zwrócić PIPE_ERR_FAIL */
  pipeline_t p2 = NULL;
  TEST_ASSERT_EQUAL(PIPE_ERR_FAIL, pipeline_create(&cfg, &p2));
  TEST_ASSERT_NULL(p2);

  /* Komendy odtwarzania w stanie STOPPED są zabronione */
  pipeline_src_cfg_t scfg = {
      .name = "dummy",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };
  TEST_ASSERT_EQUAL(PIPE_ERR_STATE, pipeline_cmd_play(p, &scfg));
  TEST_ASSERT_EQUAL(PIPE_ERR_STATE, pipeline_cmd_stop(p));

  /* Uruchomienie i zatrzymanie silnika (STOPPED -> IDLE -> STOPPED) */
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));
  TEST_ASSERT_EQUAL(PIPE_STATE_IDLE, pipeline_get_state(p));
  TEST_ASSERT_EQUAL(PIPE_ERR_STATE, pipeline_start(p));

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_stop(p));
  TEST_ASSERT_EQUAL(PIPE_STATE_STOPPED, pipeline_get_state(p));

  TEST_ASSERT_EQUAL_STRING("OK", pipeline_err_to_str(PIPE_OK));
  TEST_ASSERT_EQUAL_STRING("RUNNING",
                           pipeline_state_to_str(PIPE_STATE_RUNNING));

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_destroy(p));
  s_active_pipe = NULL;
  TEST_ASSERT_EQUAL(PIPE_ERR_INVALID_ARG, pipeline_destroy(NULL));
}

/* ====================================================================
 * 2. IZOLACJA SPRZĘTOWA I2S TX (SPRAWDZENIE CYKLU ENABLE/RECONFIG/DISABLE)
 * ==================================================================== */
TEST_CASE("pipeline: izolacja sterownika ai2s (reconfig i zapis DMA)",
          "[pipeline]") {
  s_is_pipe_test = true;
  ai2s_cfg_t icfg = {
      .port = TEST_PIPE_I2S_PORT,
      .role = I2S_ROLE_MASTER,
      .is_tx = true,
      .audio_cfg = {.rate = 44100, .bits = 16, .mode = 2, .frame_size = 4},
      .gpio_cfg = {.mclk_gpio = TEST_PIPE_I2S_MCLK,
                   .bclk_gpio = TEST_PIPE_I2S_BCLK,
                   .ws_gpio = TEST_PIPE_I2S_WS,
                   .dout_gpio = TEST_PIPE_I2S_DOUT,
                   .din_gpio = TEST_PIPE_I2S_DIN},
      .dma_cfg = {.dma_buf_count = 4, .dma_buf_len = 256, .auto_clear = true},
  };

  ai2s_t i2s = NULL;
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_create(&icfg, &i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));

  uint8_t pcm_zeros[512] = {0};
  size_t written = 0;
  TEST_ASSERT_EQUAL(AI2S_OK,
                    ai2s_write(i2s, pcm_zeros, sizeof(pcm_zeros), &written));
  TEST_ASSERT_EQUAL_UINT32(sizeof(pcm_zeros), written);

  /* Symulacja ścieżki apply_format_change(): disable -> reconfig -> enable */
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));
  ai2s_audio_cfg_t cfg48 = {
      .rate = 48000, .bits = 24, .mode = 2, .frame_size = 8};
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_reconfig(i2s, &cfg48));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK,
                    ai2s_write(i2s, pcm_zeros, sizeof(pcm_zeros), &written));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_destroy(i2s));
}

/* ====================================================================
 * 3. KRÓTKI PLIK WAV (< PREBUFFER_BYTES, WCZESNY EOS W JEDNEJ PACZCE)
 * ==================================================================== */
TEST_CASE(
    "pipeline: krotki plik WAV mniejszy niz prebuffer_bytes (wczesny EOS)",
    "[pipeline]") {
  const size_t cap = 4U * 1024U;
  uint8_t *wav_buf = test_alloc_psram(cap, &s_active_buf1);
  TEST_ASSERT_NOT_NULL(wav_buf);

  /* 256 ramek * 4 B + 44 B = 1068 B (< 2048 B prebuffer_bytes) */
  size_t wav_len = build_wav_stream(wav_buf, cap, 44100, 2, 16, 256);
  TEST_ASSERT_EQUAL_UINT32(1068, wav_len);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  s_src1.data = wav_buf;
  s_src1.size = wav_len;
  s_src1.chunk_size =
      2048; /* Cały plik w jednym read() z jednoczesnym eos=true */

  pipeline_src_cfg_t scfg = {
      .name = "short_wav_early_eos",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg));

  if (!wait_flag_true(&s_tr.got_eos, 2000)) {
    print_pipe_diag(p, "SHORT_WAV_EOS_TIMEOUT");
    TEST_FAIL_MESSAGE("Krotki WAV nie wyemitowal PIPE_EVT_EOS!");
  }
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_IDLE, 500));
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src1.open_cnt));
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src1.close_cnt));

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
}

/* ====================================================================
 * 4. ODTWARZANIE WAV 16-BIT 44.1 KHZ STEREO DO EOS I DIAGNOSTYKA
 * ==================================================================== */
TEST_CASE(
    "pipeline: odtwarzanie WAV 16-bit 44.1kHz stereo do EOS i diagnostyka",
    "[pipeline]") {
  const size_t cap = 16U * 1024U;
  uint8_t *wav_buf = test_alloc_psram(cap, &s_active_buf1);
  TEST_ASSERT_NOT_NULL(wav_buf);

  size_t wav_len = build_wav_stream(wav_buf, cap, 44100, 2, 16, 2048);
  TEST_ASSERT_GREATER_THAN(44, wav_len);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  s_src1.data = wav_buf;
  s_src1.size = wav_len;
  s_src1.chunk_size = 512;

  pipeline_src_cfg_t scfg = {
      .name = "wav_44k_16b",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg));

  /* Krok A: wejście w RUNNING po pre-bufferingu */
  if (!wait_flag_true(&s_tr.got_running, 1000)) {
    print_pipe_diag(p, "WAV_NO_RUNNING");
    TEST_FAIL_MESSAGE("Potok nie wszedl w stan RUNNING!");
  }

  /* Krok B: wykrycie formatu WAV przez dekoder */
  if (!wait_flag_true(&s_tr.got_format_changed, 1000)) {
    print_pipe_diag(p, "WAV_NO_FMT");
    TEST_FAIL_MESSAGE("Dekoder nie zglosil FORMAT_CHANGED!");
  }

  /* Krok C: zakończenie odtwarzania i emisja PIPE_EVT_EOS */
  if (!wait_flag_true(&s_tr.got_eos, 2000)) {
    print_pipe_diag(p, "WAV_NO_EOS");
    TEST_FAIL_MESSAGE("Potok utknal przed emisja PIPE_EVT_EOS!");
  }

  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_IDLE, 500));
  TEST_ASSERT_TRUE(atomic_load(&s_tr.got_buffering));
  TEST_ASSERT_FALSE(atomic_load(&s_tr.got_error));

  TEST_ASSERT_EQUAL_UINT32(44100, s_tr.last_info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(2, s_tr.last_info.channels);
  TEST_ASSERT_EQUAL_UINT8(16, s_tr.last_info.bits);
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src1.open_cnt));
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src1.close_cnt));

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.tracks_played);
  TEST_ASSERT_EQUAL_UINT32(1, diag.eos_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.src_err_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.dec_err_cnt);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.i2s_diag.wr_bytes);

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_reset_diag(p));
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(0, diag.tracks_played);
  TEST_ASSERT_EQUAL_UINT32(0, diag.eos_cnt);

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
}

/* ====================================================================
 * 5. REKONFIGURACJA W LOCIE (16b/44.1kHz -> 24b/48kHz) I ZMIANA ŹRÓDŁA
 * ==================================================================== */
TEST_CASE("pipeline: rekonfiguracja w locie (16b/44.1kHz -> 24b/48kHz) i "
          "przelaczanie zrodel",
          "[pipeline]") {
  const size_t cap = 24U * 1024U;
  uint8_t *wav1 = test_alloc_psram(cap, &s_active_buf1);
  uint8_t *wav2 = test_alloc_psram(cap, &s_active_buf2);
  TEST_ASSERT_NOT_NULL(wav1);
  TEST_ASSERT_NOT_NULL(wav2);

  /* Utwór 1: ciągły strumień 44.1 kHz / 16-bit stereo */
  size_t len1 = build_wav_stream(wav1, cap, 44100, 2, 16, 1024);
  /* Utwór 2: skończony plik 48 kHz / 24-bit stereo */
  size_t len2 = build_wav_stream(wav2, cap, 48000, 2, 24, 2048);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  s_src1.data = wav1;
  s_src1.size = len1;
  s_src1.chunk_size = 512;
  s_src1.loop_after_header = true;

  pipeline_src_cfg_t scfg1 = {
      .name = "track1_44k",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg1));
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_RUNNING, 1000));
  TEST_ASSERT_TRUE(wait_flag_true(&s_tr.got_format_changed, 1000));
  TEST_ASSERT_EQUAL_UINT32(44100, s_tr.last_info.sample_rate);

  /* Przełączamy na Utwór 2 (48 kHz / 24-bit) w trakcie grania Utworu 1 */
  atomic_store(&s_tr.got_format_changed, false);
  s_src2.data = wav2;
  s_src2.size = len2;
  s_src2.chunk_size = 768;
  s_src2.loop_after_header = false;

  pipeline_src_cfg_t scfg2 = {
      .name = "track2_48k_24b",
      .ops = &s_test_src_ops,
      .ctx = &s_src2,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg2));
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src1.close_cnt));

  if (!wait_flag_true(&s_tr.got_eos, 2500)) {
    print_pipe_diag(p, "TRACK2_RECONFIG_NO_EOS");
    TEST_FAIL_MESSAGE("Utwor 2 po rekonfiguracji nie dotarl do EOS!");
  }
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_IDLE, 500));
  TEST_ASSERT_TRUE(atomic_load(&s_tr.got_format_changed));

  /* Po EOS strumień jest wyczyszczony (PIPE_STATE_IDLE), więc format
   * odtworzonego utworu weryfikujemy ze zdarzenia PIPE_EVT_FORMAT_CHANGED */
  TEST_ASSERT_EQUAL_UINT32(48000, s_tr.last_info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(2, s_tr.last_info.channels);
  TEST_ASSERT_EQUAL_UINT8(24, s_tr.last_info.bits);

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(2, diag.tracks_played);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1, diag.i2s_diag.reconfig_cnt);

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
  test_free_psram(&s_active_buf2);
}

/* ====================================================================
 * 6. PAUZA, WZNOWIENIE ORAZ NATYCHMIASTOWY CMD_STOP
 * ==================================================================== */
TEST_CASE(
    "pipeline: pauza, wznowienie (pause/resume) oraz natychmiastowy cmd_stop",
    "[pipeline]") {
  const size_t cap = 16U * 1024U;
  uint8_t *wav_buf = test_alloc_psram(cap, &s_active_buf1);
  TEST_ASSERT_NOT_NULL(wav_buf);
  size_t wav_len = build_wav_stream(wav_buf, cap, 44100, 2, 16, 1024);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  s_src1.data = wav_buf;
  s_src1.size = wav_len;
  s_src1.chunk_size = 512;
  s_src1.loop_after_header = true;

  pipeline_src_cfg_t scfg = {
      .name = "live_stream",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg));
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_RUNNING, 1000));
  vTaskDelay(pdMS_TO_TICKS(40));

  /* Pauza */
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_pause(p));
  TEST_ASSERT_EQUAL(PIPE_STATE_PAUSED, pipeline_get_state(p));
  TEST_ASSERT_TRUE(atomic_load(&s_tr.got_paused));
  TEST_ASSERT_EQUAL(PIPE_ERR_STATE, pipeline_cmd_pause(p));

  pipeline_diag_t diag1 = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag1));
  TEST_ASSERT_FALSE(diag1.i2s_diag.is_enabled);

  vTaskDelay(pdMS_TO_TICKS(50));
  pipeline_diag_t diag2 = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag2));
  TEST_ASSERT_EQUAL_UINT32(diag1.i2s_diag.wr_bytes, diag2.i2s_diag.wr_bytes);

  /* Wznowienie */
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_resume(p));
  TEST_ASSERT_EQUAL(PIPE_STATE_RUNNING, pipeline_get_state(p));
  vTaskDelay(pdMS_TO_TICKS(50));

  pipeline_diag_t diag3 = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag3));
  TEST_ASSERT_TRUE(diag3.i2s_diag.is_enabled);
  TEST_ASSERT_GREATER_THAN_UINT32(diag2.i2s_diag.wr_bytes,
                                  diag3.i2s_diag.wr_bytes);

  /* Natychmiastowe zatrzymanie strumienia ciągłego */
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_stop(p));
  TEST_ASSERT_EQUAL(PIPE_STATE_IDLE, pipeline_get_state(p));
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src1.close_cnt));

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
}

/* ====================================================================
 * 7. TRYB RAW PCM BYPASS (is_raw_pcm == true, ŚCIEŻKA I2S DIN)
 * ==================================================================== */
TEST_CASE("pipeline: tryb raw PCM bypass (is_raw_pcm = true, sciezka I2S DIN)",
          "[pipeline]") {
  const size_t raw_bytes = 2048U * 8U;
  uint8_t *raw_buf = test_alloc_psram(raw_bytes, &s_active_buf1);
  TEST_ASSERT_NOT_NULL(raw_buf);
  memset(raw_buf, 0x22, raw_bytes);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  s_src1.data = raw_buf;
  s_src1.size = raw_bytes;
  s_src1.chunk_size = 1024;

  pipeline_src_cfg_t scfg = {
      .name = "i2s_din_pcm",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = true,
      .pcm_cfg = {.rate = 48000, .bits = 24, .mode = 2, .frame_size = 8},
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg));
  if (!wait_flag_true(&s_tr.got_eos, 2000)) {
    print_pipe_diag(p, "RAW_PCM_NO_EOS");
    TEST_FAIL_MESSAGE("Raw PCM bypass nie dotarl do EOS!");
  }
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_IDLE, 500));

  /* Format surowego PCM zapisany przy wejściu w stan RUNNING */
  TEST_ASSERT_EQUAL_UINT32(48000, s_tr.last_info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(2, s_tr.last_info.channels);
  TEST_ASSERT_EQUAL_UINT8(24, s_tr.last_info.bits);

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(raw_bytes, diag.i2s_diag.wr_bytes);
  TEST_ASSERT_EQUAL_UINT32(2048, diag.i2s_diag.wr_frames);
  TEST_ASSERT_EQUAL_UINT32(0, diag.dec_err_cnt);

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
}

/* ====================================================================
 * 8. SKLEJANIE RAMKI NA GRANICY PIERŚCIENIA BUF_CMP (SEAM_BUF)
 * ==================================================================== */
TEST_CASE("pipeline: sklejanie ramki na granicy pierscienia buf_cmp (seam_buf)",
          "[pipeline]") {
  const size_t cap = 16U * 1024U;
  uint8_t *wav_buf = test_alloc_psram(cap, &s_active_buf1);
  TEST_ASSERT_NOT_NULL(wav_buf);
  size_t wav_len = build_wav_stream(wav_buf, cap, 44100, 2, 16, 2048);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  cfg.cmp_buf_bytes = 2048U;
  cfg.prebuffer_bytes = 512U;

  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  s_src1.data = wav_buf;
  s_src1.size = wav_len;
  s_src1.chunk_size = 333;

  pipeline_src_cfg_t scfg = {
      .name = "wrap_test_wav",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg));
  if (!wait_flag_true(&s_tr.got_eos, 2500)) {
    print_pipe_diag(p, "SEAM_WRAP_NO_EOS");
    TEST_FAIL_MESSAGE("Test zawijania buf_cmp nie dotarl do EOS!");
  }
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_IDLE, 500));
  TEST_ASSERT_FALSE(atomic_load(&s_tr.got_error));

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.eos_cnt);
  TEST_ASSERT_EQUAL_UINT32(2048, diag.i2s_diag.wr_frames);

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
}

/* ====================================================================
 * 9. OBSŁUGA BŁĘDÓW ŹRÓDŁA (OPEN/READ FAIL) I POWRÓT ZE STANU ERROR
 * ==================================================================== */
TEST_CASE(
    "pipeline: obsluga bledow zrodla (open/read fail) i powrot ze stanu ERROR",
    "[pipeline]") {
  const size_t cap = 16U * 1024U;
  uint8_t *wav_buf = test_alloc_psram(cap, &s_active_buf1);
  TEST_ASSERT_NOT_NULL(wav_buf);
  size_t wav_len = build_wav_stream(wav_buf, cap, 44100, 2, 16, 2048);

  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  /* Przypadek A: błąd przy otwieraniu źródła (ops->open == false) */
  s_src1.data = wav_buf;
  s_src1.size = wav_len;
  s_src1.open_should_fail = true;

  pipeline_src_cfg_t scfg_open = {
      .name = "bad_open",
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };
  TEST_ASSERT_EQUAL(PIPE_ERR_FAIL, pipeline_cmd_play(p, &scfg_open));
  TEST_ASSERT_EQUAL(PIPE_STATE_IDLE, pipeline_get_state(p));

  /* Przypadek B: krytyczny błąd odczytu (ops->read == false) w połowie */
  s_src2.data = wav_buf;
  s_src2.size = wav_len;
  s_src2.chunk_size = 512;
  s_src2.fail_at_offset = 4096U;

  pipeline_src_cfg_t scfg_read = {
      .name = "bad_read",
      .ops = &s_test_src_ops,
      .ctx = &s_src2,
      .is_raw_pcm = false,
      .codec = ADEC_CODEC_WAV,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg_read));
  TEST_ASSERT_TRUE(wait_flag_true(&s_tr.got_error, 2000));
  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_ERROR, 500));
  TEST_ASSERT_EQUAL_UINT32(1, atomic_load(&s_src2.close_cnt));

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.src_err_cnt);

  /* Wyjście ze stanu ERROR przez pipeline_cmd_stop() -> powrót do IDLE */
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_stop(p));
  TEST_ASSERT_EQUAL(PIPE_STATE_IDLE, pipeline_get_state(p));

  test_cleanup_pipeline(&p);
  test_free_psram(&s_active_buf1);
}

/* ====================================================================
 * Deklaracje zasobów osadzonych przez EMBED_FILES w CMakeLists.txt
 * ==================================================================== */

extern const uint8_t tone_mp3_start[] asm("_binary_tone_mp3_start");
extern const uint8_t tone_mp3_end[] asm("_binary_tone_mp3_end");

extern const uint8_t tone_aac_start[] asm("_binary_tone_aac_start");
extern const uint8_t tone_aac_end[] asm("_binary_tone_aac_end");

extern const uint8_t
    tone_24b_96k_flac_start[] asm("_binary_tone_24b_96k_flac_start");
extern const uint8_t
    tone_24b_96k_flac_end[] asm("_binary_tone_24b_96k_flac_end");

extern const uint8_t
    tone_16b_48k_wav_start[] asm("_binary_tone_16b_48k_wav_start");
extern const uint8_t tone_16b_48k_wav_end[] asm("_binary_tone_16b_48k_wav_end");

extern const uint8_t
    tone_32b_96k_wav_start[] asm("_binary_tone_32b_96k_wav_start");
extern const uint8_t tone_32b_96k_wav_end[] asm("_binary_tone_32b_96k_wav_end");

static void run_embedded_track_to_eos(pipeline_t p, const char *name,
                                      adec_codec_t codec, const uint8_t *start,
                                      const uint8_t *end, size_t chunk_size,
                                      uint32_t expected_rate,
                                      uint8_t expected_bits,
                                      uint32_t timeout_ms) {
  size_t len = (size_t)(end - start);
  TEST_ASSERT_GREATER_THAN_UINT32(0, len);

  memset(&s_tr, 0, sizeof(s_tr));
  memset(&s_src1, 0, sizeof(s_src1));

  s_src1.data = start;
  s_src1.size = len;
  s_src1.chunk_size = chunk_size;

  pipeline_src_cfg_t scfg = {
      .name = name,
      .ops = &s_test_src_ops,
      .ctx = &s_src1,
      .is_raw_pcm = false,
      .codec = codec,
  };

  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(p, &scfg));

  if (!wait_flag_true(&s_tr.got_format_changed, timeout_ms)) {
    print_pipe_diag(p, name);
    TEST_FAIL_MESSAGE("Dekoder nie wykryl formatu osadzonego pliku!");
  }

  if (!wait_flag_true(&s_tr.got_eos, timeout_ms)) {
    print_pipe_diag(p, name);
    TEST_FAIL_MESSAGE("Osadzony plik nie dotarl do PIPE_EVT_EOS!");
  }

  TEST_ASSERT_TRUE(wait_state_eq(p, PIPE_STATE_IDLE, 500));
  TEST_ASSERT_FALSE(atomic_load(&s_tr.got_error));

  if (expected_rate > 0U) {
    TEST_ASSERT_EQUAL_UINT32(expected_rate, s_tr.last_info.sample_rate);
  }
  if (expected_bits > 0U) {
    TEST_ASSERT_EQUAL_UINT8(expected_bits, s_tr.last_info.bits);
  }
  TEST_ASSERT_GREATER_THAN_UINT8(0, s_tr.last_info.channels);
}

/* ====================================================================
 * 10. ODTWARZANIE OSADZONEGO PLIKU MP3 (PULL READ Z FLASH)
 * ==================================================================== */
TEST_CASE("pipeline: odtwarzanie osadzonego pliku MP3 (tone.mp3) do EOS",
          "[pipeline]") {
  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  run_embedded_track_to_eos(p, "tone.mp3", ADEC_CODEC_MP3, tone_mp3_start,
                            tone_mp3_end, 512U, 0U, 16U, 8000U);

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.eos_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.dec_err_cnt);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.dec_diag.frames_decoded);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.i2s_diag.wr_bytes);

  test_cleanup_pipeline(&p);
}

/* ====================================================================
 * 11. ODTWARZANIE OSADZONEGO PLIKU AAC ADTS (PULL READ Z FLASH)
 * ==================================================================== */
TEST_CASE("pipeline: odtwarzanie osadzonego pliku AAC (tone.aac) do EOS",
          "[pipeline]") {
  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  run_embedded_track_to_eos(p, "tone.aac", ADEC_CODEC_AAC, tone_aac_start,
                            tone_aac_end, 512U, 0U, 16U, 8000U);

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.eos_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.dec_err_cnt);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.dec_diag.frames_decoded);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.i2s_diag.wr_bytes);

  test_cleanup_pipeline(&p);
}

/* ====================================================================
 * 12. ODTWARZANIE FLAC 24-BIT / 96 KHZ (KONWERSJA 24->32b I RECONFIG I2S)
 * ==================================================================== */
TEST_CASE("pipeline: odtwarzanie FLAC 24-bit 96kHz (tone_24b_96k.flac) do EOS",
          "[pipeline]") {
  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  run_embedded_track_to_eos(p, "tone_24b_96k.flac", ADEC_CODEC_FLAC,
                            tone_24b_96k_flac_start, tone_24b_96k_flac_end,
                            1024U, 96000U, 24U, 4000U);

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.eos_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.dec_err_cnt);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.dec_diag.frames_decoded);
  /* Ramka 24-bit stereo po konwersji do kontenera 32-bit ma 8 bajtów */
  TEST_ASSERT_EQUAL_UINT32(0, diag.i2s_diag.wr_bytes % 8U);

  test_cleanup_pipeline(&p);
}

/* ====================================================================
 * 13. PRZEŁĄCZANIE FORMATÓW PCM / HI-RES (16b/48k -> 32b/96k -> FLAC 24b/96k)
 * ==================================================================== */
TEST_CASE("pipeline: przelaczanie formatow Hi-Res (16b/48k -> 32b/96k -> FLAC "
          "24b/96k)",
          "[pipeline]") {
  pipeline_cfg_t cfg = make_default_pipe_cfg(&s_tr);
  pipeline_t p = NULL;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&cfg, &p));
  s_active_pipe = p;
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(p));

  /* 1. WAV 16-bit / 48 kHz */
  run_embedded_track_to_eos(p, "tone_16b_48k.wav", ADEC_CODEC_WAV,
                            tone_16b_48k_wav_start, tone_16b_48k_wav_end, 1024U,
                            48000U, 16U, 3000U);

  /* 2. WAV 32-bit / 96 kHz */
  run_embedded_track_to_eos(p, "tone_32b_96k.wav", ADEC_CODEC_WAV,
                            tone_32b_96k_wav_start, tone_32b_96k_wav_end, 2048U,
                            96000U, 32U, 4000U);

  /* 3. FLAC 24-bit / 96 kHz */
  run_embedded_track_to_eos(p, "tone_24b_96k.flac", ADEC_CODEC_FLAC,
                            tone_24b_96k_flac_start, tone_24b_96k_flac_end,
                            1024U, 96000U, 24U, 4000U);

  pipeline_diag_t diag = {0};
  TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(p, &diag));
  TEST_ASSERT_EQUAL_UINT32(3, diag.tracks_played);
  TEST_ASSERT_EQUAL_UINT32(3, diag.eos_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.dec_err_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.src_err_cnt);

  test_cleanup_pipeline(&p);
}
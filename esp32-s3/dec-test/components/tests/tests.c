#include "tests.h"
#include "abuf.h"
#include "adec.h"
#include "ai2s.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// Symbole wygenerowane przez EMBED_FILES
extern const uint8_t test5s_flac_start[] asm("_binary_test5s_flac_start");
extern const uint8_t test5s_flac_end[] asm("_binary_test5s_flac_end");

static const char *TAG = "tests";

// Piny I2S
#define TEST_I2S_PORT I2S_NUM_0
#define TEST_I2S_MCLK_GPIO 4
#define TEST_I2S_BCLK_GPIO 5
#define TEST_I2S_WS_GPIO 6
#define TEST_I2S_DOUT_GPIO 7
#define TEST_I2S_DIN_GPIO -1

// Rozmiary okien zero-copy dla FLAC 24-bit/48 kHz (max_frame ~ 23.8 KB, PCM =
// 36864 B)
#define MAX_CMP_READ_BYTES 32768
#define CMP_BUF_CAPACITY_BYTES (1024 * 1024)
#define MAX_PCM_FRAME_BYTES 36864
// 294912 B = 8 * 36864 B = 9 * 32768 B (idealne wyrównanie do końca
// pierścienia)
#define PCM_BUF_CAPACITY_BYTES 294912

#define TEST_CHECK(cond, msg)                                                  \
  do {                                                                         \
    if (!(cond)) {                                                             \
      ESP_LOGE(TAG, "[FAIL] %s (linia %d): %s", __func__, __LINE__, (msg));    \
      return false;                                                            \
    }                                                                          \
  } while (0)

/* ====================================================================
 * 1. TESTY JEDNOSTKOWE MODUŁU ABUF
 * ==================================================================== */
static bool test_abuf_unit(void) {
  ESP_LOGI(TAG, "=== [1/4] Test jednostkowy: abuf ===");

  abuf_t b = NULL;
  abuf_cfg_t bad_cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 4, .frame_size = 4};

  TEST_CHECK(abuf_create(NULL, &b) == ABUF_ERR_INVALID_ARG, "create(NULL, &b)");
  TEST_CHECK(abuf_create(&bad_cfg, NULL) == ABUF_ERR_INVALID_ARG,
             "create(cfg, NULL)");
  TEST_CHECK(abuf_create(&bad_cfg, &b) == ABUF_ERR_TOO_SMALL,
             "capacity < 2*frame_size");
  TEST_CHECK(b == NULL, "out == NULL po bledzie");

  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 16, .frame_size = 4};
  TEST_CHECK(abuf_create(&cfg, &b) == ABUF_OK && b != NULL, "abuf_create OK");

  size_t fill = 0, space = 0, cap = 0;
  uint32_t fsize = 0;
  abuf_fill(b, &fill);
  abuf_space(b, &space);
  abuf_capacity(b, &cap);
  abuf_frame_size(b, &fsize);

  TEST_CHECK(fill == 0, "poczatkowy fill == 0");
  TEST_CHECK(cap == 16, "fizyczna pojemnosc == 16");
  TEST_CHECK(space == 12, "uzyteczne miejsce == cap - frame_size");
  TEST_CHECK(fsize == 4, "frame_size == 4");

  const uint32_t tx_data[5] = {0x11111111, 0x22222222, 0x33333333, 0x44444444,
                               0x55555555};
  uint32_t rx_data[5] = {0};
  size_t written = 0, read = 0;

  TEST_CHECK(abuf_write(b, tx_data, 12, &written) == ABUF_OK && written == 12,
             "write 12B");
  TEST_CHECK(abuf_read(b, rx_data, 8, &read) == ABUF_OK && read == 8,
             "read 8B");

  TEST_CHECK(abuf_write(b, &tx_data[3], 8, &written) == ABUF_OK && written == 8,
             "wrap write 8B");
  TEST_CHECK(abuf_read(b, &rx_data[2], 12, &read) == ABUF_OK && read == 12,
             "wrap read 12B");
  TEST_CHECK(memcmp(tx_data, rx_data, sizeof(tx_data)) == 0,
             "integralnosc danych po wrap-around");

  TEST_CHECK(abuf_write(b, tx_data, 8, &written) == ABUF_OK,
             "write przed flush");
  TEST_CHECK(abuf_flush(b) == ABUF_OK, "abuf_flush");
  abuf_fill(b, &fill);
  TEST_CHECK(fill == 0, "fill == 0 po flush");

  abuf_diag_t diag = {0};
  TEST_CHECK(abuf_get_diag(b, &diag) == ABUF_OK, "abuf_get_diag");
  TEST_CHECK(diag.fr_written == 7 && diag.fr_read == 5 && diag.fr_hwm == 3,
             "liczniki diagnostyczne");
  TEST_CHECK(abuf_reset_diag(b) == ABUF_OK, "abuf_reset_diag");

  abuf_cfg_t re_cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 16, .frame_size = 2};
  TEST_CHECK(abuf_reinit(b, &re_cfg) == ABUF_OK, "abuf_reinit 2B");
  abuf_frame_size(b, &fsize);
  TEST_CHECK(fsize == 2, "nowy frame_size == 2");

  abuf_cfg_t too_big = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 64, .frame_size = 2};
  TEST_CHECK(abuf_reinit(b, &too_big) == ABUF_ERR_NO_MEM,
             "reinit > pojemnosc fizyczna");

  TEST_CHECK(abuf_destroy(b) == ABUF_OK, "abuf_destroy");
  ESP_LOGI(TAG, "[PASS] test_abuf_unit");
  return true;
}

/* ====================================================================
 * 2. TESTY JEDNOSTKOWE MODUŁU ADEC
 * ==================================================================== */
static bool test_adec_unit(void) {
  ESP_LOGI(TAG, "=== [2/4] Test jednostkowy: adec ===");

  adec_t dec = NULL;
  adec_cfg_t bad_codec = {.codec = (adec_codec_t)99};

  TEST_CHECK(adec_create(NULL, &dec) == ADEC_ERR_INVALID_ARG,
             "create(NULL, &dec)");
  TEST_CHECK(adec_create(&bad_codec, &dec) == ADEC_ERR_NOT_SUPPORTED,
             "nieobslugiwany kodek");
  TEST_CHECK(dec == NULL, "out == NULL po bledzie");

  adec_cfg_t cfg = {.codec = ADEC_CODEC_FLAC};
  TEST_CHECK(adec_create(&cfg, &dec) == ADEC_OK && dec != NULL,
             "adec_create FLAC");

  adec_info_t info = {0};
  TEST_CHECK(adec_get_info(dec, &info) == ADEC_OK, "adec_get_info");
  TEST_CHECK(info.sample_rate == 0 && info.channels == 0,
             "info wyzerowane przed dekodowaniem");

  TEST_CHECK(adec_reset(dec) == ADEC_OK, "adec_reset");

  adec_cfg_t wav_cfg = {.codec = ADEC_CODEC_WAV};
  TEST_CHECK(adec_reinit(dec, &wav_cfg) == ADEC_OK, "adec_reinit WAV");

  adec_diag_t diag = {0};
  TEST_CHECK(adec_get_diag(dec, &diag) == ADEC_OK, "adec_get_diag");
  TEST_CHECK(adec_reset_diag(dec) == ADEC_OK, "adec_reset_diag");
  TEST_CHECK(strcmp(adec_err_to_str(ADEC_OK), "UNKNOWN") != 0,
             "adec_err_to_str");

  TEST_CHECK(adec_destroy(dec) == ADEC_OK, "adec_destroy");
  ESP_LOGI(TAG, "[PASS] test_adec_unit");
  return true;
}

/* ====================================================================
 * 3. TESTY JEDNOSTKOWE MODUŁU AI2S
 * ==================================================================== */
static bool test_ai2s_unit(void) {
  ESP_LOGI(TAG, "=== [3/4] Test jednostkowy: ai2s ===");

  ai2s_t i2s = NULL;
  TEST_CHECK(ai2s_create(NULL, &i2s) == AI2S_ERR_INVALID_ARG,
             "create(NULL, &i2s)");

  ai2s_cfg_t cfg = {
      .port = TEST_I2S_PORT,
      .role = I2S_ROLE_MASTER,
      .is_tx = true,
      .audio_cfg = {.rate = 44100, .bits = 16, .mode = 2, .frame_size = 4},
      .gpio_cfg = {.mclk_gpio = TEST_I2S_MCLK_GPIO,
                   .bclk_gpio = TEST_I2S_BCLK_GPIO,
                   .ws_gpio = TEST_I2S_WS_GPIO,
                   .dout_gpio = TEST_I2S_DOUT_GPIO,
                   .din_gpio = TEST_I2S_DIN_GPIO},
      .dma_cfg = {.dma_buf_count = 4, .dma_buf_len = 256, .auto_clear = true},
  };

  ai2s_err_t err = ai2s_create(&cfg, &i2s);
  TEST_CHECK(err == AI2S_OK && i2s != NULL, "ai2s_create TX");

  ai2s_audio_cfg_t cfg_48k = {
      .rate = 48000, .bits = 16, .mode = 2, .frame_size = 4};
  TEST_CHECK(ai2s_reconfig(i2s, &cfg_48k) == AI2S_OK, "ai2s_reconfig 48kHz");

  TEST_CHECK(ai2s_enable(i2s) == AI2S_OK, "ai2s_enable");

  uint8_t silence[256] = {0};
  size_t written = 0;
  TEST_CHECK(ai2s_write(i2s, silence, 255, &written) == AI2S_ERR_INVALID_ARG,
             "write niepodzielne przez frame_size");

  TEST_CHECK(ai2s_write(i2s, silence, sizeof(silence), &written) == AI2S_OK &&
                 written == sizeof(silence),
             "ai2s_write 256B");

  ai2s_diag_t diag = {0};
  TEST_CHECK(ai2s_get_diag(i2s, &diag) == AI2S_OK, "ai2s_get_diag");
  TEST_CHECK(diag.is_enabled && diag.reconfig_cnt == 1 &&
                 diag.wr_bytes == 256 && diag.wr_frames == 64,
             "diagnostyka ai2s");

  TEST_CHECK(ai2s_reset_diag(i2s) == AI2S_OK, "ai2s_reset_diag");
  TEST_CHECK(ai2s_disable(i2s) == AI2S_OK, "ai2s_disable");
  TEST_CHECK(ai2s_deinit(i2s) == AI2S_OK, "ai2s_deinit");
  TEST_CHECK(ai2s_destroy(i2s) == AI2S_OK, "ai2s_destroy");

  ESP_LOGI(TAG, "[PASS] test_ai2s_unit");
  return true;
}

/* ====================================================================
 * 4. TEST INTEGRACYJNY POTOKU: Producer -> abuf -> adec -> abuf -> (ai2s)
 *    100% ZERO-COPY (bez buforów tymczasowych)
 * ==================================================================== */
typedef struct {
  abuf_t buf_cmp;
  abuf_t buf_pcm;
  adec_t dec;
  ai2s_t i2s;
  size_t file_size;
  uint32_t pcm_frame_size;

  _Atomic bool producer_done;
  _Atomic bool consumer_done;
  _Atomic bool abort_test;
  _Atomic bool format_changed;
} test_ctx_t;

static void drain_pcm_buffer(test_ctx_t *ctx) {
  while (true) {
    void *ptr = NULL;
    size_t avail = 0;
    abuf_read_acquire(ctx->buf_pcm, &ptr, MAX_PCM_FRAME_BYTES, &avail);
    if (avail == 0) {
      break;
    }
    if (ctx->i2s != NULL) {
      size_t written = 0;
      if (ai2s_write(ctx->i2s, ptr, avail, &written) != AI2S_OK) {
        atomic_store(&ctx->abort_test, true);
      }
    }
    abuf_read_release(ctx->buf_pcm, avail);
  }
}

static void producer_task(void *arg) {
  test_ctx_t *ctx = (test_ctx_t *)arg;
  size_t offset = 0;

  ESP_LOGI(TAG, "[Producer] Start na rdzeniu %d", xPortGetCoreID());

  while (offset < ctx->file_size && !atomic_load(&ctx->abort_test)) {
    void *dst = NULL;
    size_t acquired = 0;

    abuf_write_acquire(ctx->buf_cmp, &dst, MAX_CMP_READ_BYTES, &acquired);
    if (acquired == 0) {
      abuf_wait_space(ctx->buf_cmp, 10);
      continue;
    }

    if (offset + acquired > ctx->file_size) {
      acquired = ctx->file_size - offset;
    }

    memcpy(dst, test5s_flac_start + offset, acquired);
    abuf_write_commit(ctx->buf_cmp, acquired);
    offset += acquired;
  }

  ESP_LOGI(TAG, "[Producer] Zakończono wysyłanie %u bajtów.", (unsigned)offset);
  atomic_store(&ctx->producer_done, true);
  vTaskDelete(NULL);
}

static void decoder_task(void *arg) {
  test_ctx_t *ctx = (test_ctx_t *)arg;
  uint32_t total_pcm_bytes = 0;

  ESP_LOGI(TAG, "[Decoder] Start na rdzeniu %d", xPortGetCoreID());

  while (!atomic_load(&ctx->abort_test)) {
    // 1. Opróżnij bufor PCM (zero-copy -> ai2s_write)
    drain_pcm_buffer(ctx);

    // 2. Sprawdź warunek zakończenia
    size_t cmp_fill = 0, pcm_fill = 0;
    abuf_fill(ctx->buf_cmp, &cmp_fill);
    abuf_fill(ctx->buf_pcm, &pcm_fill);
    bool prod_done = atomic_load(&ctx->producer_done);

    if (prod_done && cmp_fill == 0 && pcm_fill == 0) {
      break;
    }

    // Poczekaj aż uzbiera się pełna ramka wejściowa FLAC (lub koniec pliku)
    if (!prod_done && cmp_fill < MAX_CMP_READ_BYTES) {
      abuf_wait_data(ctx->buf_cmp, 5);
      continue;
    }

    // 3. Zarezerwuj okno wejściowe zero-copy w buf_cmp
    void *in_ptr = NULL;
    size_t in_len = 0;
    abuf_read_acquire(ctx->buf_cmp, &in_ptr, MAX_CMP_READ_BYTES, &in_len);
    if (in_len == 0) {
      abuf_wait_data(ctx->buf_cmp, 10);
      continue;
    }

    abuf_fill(ctx->buf_cmp, &cmp_fill);
    bool is_eos = atomic_load(&ctx->producer_done) && (cmp_fill == in_len);

    // 4. Zarezerwuj okno wyjściowe zero-copy w buf_pcm
    void *out_ptr = NULL;
    size_t out_cap = 0;
    abuf_write_acquire(ctx->buf_pcm, &out_ptr, MAX_PCM_FRAME_BYTES, &out_cap);

    if (out_cap < MAX_PCM_FRAME_BYTES) {
      abuf_write_commit(ctx->buf_pcm, 0);
      abuf_read_release(ctx->buf_cmp, 0);
      abuf_wait_space(ctx->buf_pcm, 10);
      continue;
    }

    // 5. Dekoduj bezpośrednio z buf_cmp do buf_pcm (100% zero-copy)
    size_t consumed = 0, produced = 0;
    adec_info_t info = {0};
    adec_err_t err = adec_decode(ctx->dec, in_ptr, in_len, is_eos, &consumed,
                                 out_ptr, out_cap, &produced, &info);

    // 6. Zatwierdź dane wejściowe
    abuf_read_release(ctx->buf_cmp, consumed);

    if (err == ADEC_ERR_FORMAT_CHANGED) {
      // Anuluj otwarte okno przed reinit() bufora, ale zachowaj już zdekodowane
      // dane
      abuf_write_commit(ctx->buf_pcm, 0);

      uint8_t container_bytes = (info.bits == 24) ? 4 : (info.bits / 8);
      uint32_t new_frame_size = (uint32_t)info.channels * container_bytes;
      ESP_LOGI(TAG,
               "[Decoder] Zmiana formatu: %lu Hz, %u kan., %u bit (frame=%luB)",
               (unsigned long)info.sample_rate, info.channels, info.bits,
               (unsigned long)new_frame_size);

      if (new_frame_size > 0 && new_frame_size != ctx->pcm_frame_size) {
        drain_pcm_buffer(ctx);
        abuf_cfg_t re_pcm = {.mem = ABUF_MEM_PSRAM,
                             .capacity_bytes = PCM_BUF_CAPACITY_BYTES,
                             .frame_size = new_frame_size};
        if (abuf_reinit(ctx->buf_pcm, &re_pcm) != ABUF_OK) {
          ESP_LOGE(TAG, "[Decoder] Blad abuf_reinit dla nowego formatu!");
          atomic_store(&ctx->abort_test, true);
          break;
        }
        ctx->pcm_frame_size = new_frame_size;

        if (ctx->i2s != NULL) {
          ai2s_disable(ctx->i2s);
          ai2s_audio_cfg_t new_i2s_cfg = {
              .rate = info.sample_rate,
              .bits = (info.bits == 24) ? 32 : info.bits,
              .mode = info.channels,
              .frame_size = (uint8_t)new_frame_size};
          if (ai2s_reconfig(ctx->i2s, &new_i2s_cfg) != AI2S_OK ||
              ai2s_enable(ctx->i2s) != AI2S_OK) {
            ESP_LOGE(TAG, "[Decoder] Blad rekonfiguracji I2S!");
            atomic_store(&ctx->abort_test, true);
            break;
          }
        }
      }

      // Zatwierdź pierwszą ramkę już po rekonfiguracji buf_pcm i I2S
      if (produced > 0) {
        void *new_out = NULL;
        size_t new_cap = 0;
        abuf_write_acquire(ctx->buf_pcm, &new_out, produced, &new_cap);
        if (new_out != out_ptr) {
          memmove(new_out, out_ptr, produced);
        }
        abuf_write_commit(ctx->buf_pcm, produced);
      }
      atomic_store(&ctx->format_changed, true);
    } else {
      abuf_write_commit(ctx->buf_pcm, produced);

      if (err == ADEC_ERR_NO_SPACE) {
        continue;
      } else if (err != ADEC_OK) {
        ESP_LOGE(TAG, "[Decoder] Blad dekodowania: %s", adec_err_to_str(err));
        atomic_store(&ctx->abort_test, true);
        break;
      } else if (consumed == 0 && produced == 0) {
        if (is_eos) {
          abuf_read_acquire(ctx->buf_cmp, &in_ptr, cmp_fill, &in_len);
          abuf_read_release(ctx->buf_cmp, in_len);
          break;
        }
        abuf_wait_data(ctx->buf_cmp, 10);
      }
    }

    if (produced > 0) {
      total_pcm_bytes += produced;
    }
  }

  drain_pcm_buffer(ctx);

  ESP_LOGI(TAG, "[Decoder] Zakończono. Wyprodukowano PCM: %u bajtów.",
           (unsigned)total_pcm_bytes);
  atomic_store(&ctx->consumer_done, true);
  vTaskDelete(NULL);
}

static bool test_pipeline_e2e(bool with_i2s) {
  ESP_LOGI(TAG, "=== [4/4] Test potoku E2E (with_i2s=%d) ===", with_i2s);

  test_ctx_t ctx = {0};
  ctx.file_size = (size_t)(test5s_flac_end - test5s_flac_start);
  ctx.pcm_frame_size = 4;

  TEST_CHECK(ctx.file_size > 0, "osadzony plik test5s.flac nie jest pusty");

  abuf_cfg_t cfg_cmp = {.mem = ABUF_MEM_PSRAM,
                        .capacity_bytes = CMP_BUF_CAPACITY_BYTES,
                        .frame_size = 1};
  abuf_cfg_t cfg_pcm = {.mem = ABUF_MEM_PSRAM,
                        .capacity_bytes = PCM_BUF_CAPACITY_BYTES,
                        .frame_size = ctx.pcm_frame_size};

  TEST_CHECK(abuf_create(&cfg_cmp, &ctx.buf_cmp) == ABUF_OK, "create buf_cmp");
  if (abuf_create(&cfg_pcm, &ctx.buf_pcm) != ABUF_OK) {
    abuf_destroy(ctx.buf_cmp);
    return false;
  }

  adec_cfg_t dec_cfg = {.codec = ADEC_CODEC_FLAC};
  if (adec_create(&dec_cfg, &ctx.dec) != ADEC_OK) {
    abuf_destroy(ctx.buf_cmp);
    abuf_destroy(ctx.buf_pcm);
    return false;
  }

  if (with_i2s) {
    ai2s_cfg_t i2s_cfg = {
        .port = TEST_I2S_PORT,
        .role = I2S_ROLE_MASTER,
        .is_tx = true,
        .audio_cfg = {.rate = 44100, .bits = 16, .mode = 2, .frame_size = 4},
        .gpio_cfg = {.mclk_gpio = TEST_I2S_MCLK_GPIO,
                     .bclk_gpio = TEST_I2S_BCLK_GPIO,
                     .ws_gpio = TEST_I2S_WS_GPIO,
                     .dout_gpio = TEST_I2S_DOUT_GPIO,
                     .din_gpio = TEST_I2S_DIN_GPIO},
        // 480 ramek * 8 B = 3840 B <= 4092 B (limit deskryptora DMA ESP32-S3)
        .dma_cfg = {.dma_buf_count = 6, .dma_buf_len = 480, .auto_clear = true},
    };
    if (ai2s_create(&i2s_cfg, &ctx.i2s) != AI2S_OK ||
        ai2s_enable(ctx.i2s) != AI2S_OK) {
      ESP_LOGE(TAG, "Nie udalo sie zainicjalizowac ai2s dla testu E2E");
      if (ctx.i2s)
        ai2s_destroy(ctx.i2s);
      adec_destroy(ctx.dec);
      abuf_destroy(ctx.buf_cmp);
      abuf_destroy(ctx.buf_pcm);
      return false;
    }
  }

  xTaskCreatePinnedToCore(producer_task, "prod_task", 4096, &ctx, 5, NULL, 0);
  xTaskCreatePinnedToCore(decoder_task, "dec_task", 16384, &ctx, 5, NULL, 1);

  int timeout = 1500;
  while (timeout-- > 0) {
    if (atomic_load(&ctx.producer_done) && atomic_load(&ctx.consumer_done)) {
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  bool pass = true;
  if (timeout <= 0 || atomic_load(&ctx.abort_test)) {
    ESP_LOGE(TAG, "Test E2E przerwany (timeout=%d, abort=%d)", timeout,
             atomic_load(&ctx.abort_test));
    atomic_store(&ctx.abort_test, true);
    vTaskDelay(pdMS_TO_TICKS(50));
    pass = false;
  } else {
    abuf_diag_t d_cmp = {0}, d_pcm = {0};
    adec_diag_t d_dec = {0};

    abuf_get_diag(ctx.buf_cmp, &d_cmp);
    abuf_get_diag(ctx.buf_pcm, &d_pcm);
    adec_get_diag(ctx.dec, &d_dec);

    ESP_LOGI(TAG, "buf_cmp: written=%llu, read=%llu (flac=%u)",
             (unsigned long long)d_cmp.fr_written,
             (unsigned long long)d_cmp.fr_read, (unsigned)ctx.file_size);
    ESP_LOGI(TAG, "adec:    in=%llu, out=%llu, frames=%lu, errors=%lu",
             (unsigned long long)d_dec.bytes_in,
             (unsigned long long)d_dec.bytes_out,
             (unsigned long)d_dec.frames_decoded, (unsigned long)d_dec.errors);
    ESP_LOGI(TAG, "buf_pcm: written=%llu, read=%llu (frame=%luB)",
             (unsigned long long)d_pcm.fr_written,
             (unsigned long long)d_pcm.fr_read,
             (unsigned long)ctx.pcm_frame_size);

    if (!atomic_load(&ctx.format_changed))
      pass = false;
    if (d_cmp.fr_written != ctx.file_size)
      pass = false;
    if (d_cmp.fr_read != d_cmp.fr_written)
      pass = false;
    if (d_dec.bytes_out == 0 || d_dec.errors != 0)
      pass = false;
    if (d_dec.bytes_out != d_pcm.fr_written * ctx.pcm_frame_size)
      pass = false;
    if (d_pcm.fr_written != d_pcm.fr_read)
      pass = false;

    if (ctx.i2s != NULL) {
      ai2s_diag_t d_i2s = {0};
      ai2s_get_diag(ctx.i2s, &d_i2s);
      ESP_LOGI(TAG, "ai2s:    wr_bytes=%lu, wr_frames=%lu, wr_err=%lu",
               (unsigned long)d_i2s.wr_bytes, (unsigned long)d_i2s.wr_frames,
               (unsigned long)d_i2s.wr_err_cnt);
      if (d_i2s.wr_bytes != d_dec.bytes_out || d_i2s.wr_err_cnt != 0) {
        pass = false;
      }
    }
  }

  if (ctx.i2s != NULL) {
    ai2s_disable(ctx.i2s);
    ai2s_destroy(ctx.i2s);
  }
  adec_destroy(ctx.dec);
  abuf_destroy(ctx.buf_cmp);
  abuf_destroy(ctx.buf_pcm);

  ESP_LOGI(TAG, "[%s] test_pipeline_e2e", pass ? "PASS" : "FAIL");
  return pass;
}

/* ====================================================================
 * PUNKT WEJŚCIA WSZYSTKICH TESTÓW
 * ==================================================================== */
void run_all_tests(void) {
  adec_init();

  bool ok = true;
  ok &= test_abuf_unit();
  ok &= test_adec_unit();
  ok &= test_ai2s_unit();
  ok &= test_pipeline_e2e(false);
  ok &= test_pipeline_e2e(true);

  ESP_LOGI(TAG, "==========================================");
  ESP_LOGI(TAG, "PODSUMOWANIE WSZYSTKICH TESTÓW: %s", ok ? "PASS" : "FAIL");
  ESP_LOGI(TAG, "==========================================");
}
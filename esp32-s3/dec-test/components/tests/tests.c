#include "tests.h"
#include "abuf.h"
#include "adec.h"
#include "ai2s.h"

// #include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Symbole wygenerowane przez EMBED_FILES
extern const uint8_t test5s_mp3_start[] asm("_binary_test5s_mp3_start");
extern const uint8_t test5s_mp3_end[] asm("_binary_test5s_mp3_end");

static const char *TAG = "tests";

// Dostosuj piny do swojej płytki (I2S TX DMA działa nawet bez podłączonego
// DAC-a)
#define TEST_I2S_PORT I2S_NUM_0
#define TEST_I2S_BCLK_GPIO GPIO_NUM_4
#define TEST_I2S_WS_GPIO GPIO_NUM_5
#define TEST_I2S_DOUT_GPIO GPIO_NUM_6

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

  // Walidacja argumentów i minimalnego rozmiaru (wymagane min. 2 ramki)
  TEST_CHECK(abuf_create(NULL, &b) == ABUF_ERR_INVALID_ARG, "create(NULL, &b)");
  TEST_CHECK(abuf_create(&bad_cfg, NULL) == ABUF_ERR_INVALID_ARG,
             "create(cfg, NULL)");
  TEST_CHECK(abuf_create(&bad_cfg, &b) == ABUF_ERR_TOO_SMALL,
             "capacity < 2*frame_size");
  TEST_CHECK(b == NULL, "out == NULL po bledzie");

  // Utworzenie bufora 16 bajtów (4 ramki po 4B -> użyteczne 3 ramki = 12B)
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

  // Zapis i odczyt z zawinięciem wskaźników (wrap-around)
  const uint32_t tx_data[5] = {0x11111111, 0x22222222, 0x33333333, 0x44444444,
                               0x55555555};
  uint32_t rx_data[5] = {0};
  size_t written = 0, read = 0;

  // Wpisujemy 3 ramki (12B - do pełna), odczytujemy 2 ramki (8B)
  TEST_CHECK(abuf_write(b, tx_data, 12, &written) == ABUF_OK && written == 12,
             "write 12B");
  TEST_CHECK(abuf_read(b, rx_data, 8, &read) == ABUF_OK && read == 8,
             "read 8B");

  // Wpisujemy kolejne 2 ramki (8B) -> wymusza zawinięcie przez koniec tablicy
  TEST_CHECK(abuf_write(b, &tx_data[3], 8, &written) == ABUF_OK && written == 8,
             "wrap write 8B");
  TEST_CHECK(abuf_read(b, &rx_data[2], 12, &read) == ABUF_OK && read == 12,
             "wrap read 12B");
  TEST_CHECK(memcmp(tx_data, rx_data, sizeof(tx_data)) == 0,
             "integralność danych po wrap-around");

  // Test flush i diagnostyki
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

  // Reinit (zmiana frame_size na 2B bez realokacji)
  abuf_cfg_t re_cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 16, .frame_size = 2};
  TEST_CHECK(abuf_reinit(b, &re_cfg) == ABUF_OK, "abuf_reinit 2B");
  abuf_frame_size(b, &fsize);
  TEST_CHECK(fsize == 2, "nowy frame_size == 2");

  // Próba reinit ponad zaalokowany rozmiar musi zwrócić ABUF_ERR_NO_MEM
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

  adec_cfg_t cfg = {.codec = ADEC_CODEC_MP3};
  TEST_CHECK(adec_create(&cfg, &dec) == ADEC_OK && dec != NULL,
             "adec_create MP3");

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
      .gpio_cfg = {.mclk_gpio = 4,
                   .bclk_gpio = 5,
                   .ws_gpio = 6,
                   .dout_gpio = 7,
                   .din_gpio = -1},
      .dma_cfg = {.dma_buf_count = 4, .dma_buf_len = 256, .auto_clear = true},
  };

  ai2s_err_t err = ai2s_create(&cfg, &i2s);
  TEST_CHECK(err == AI2S_OK && i2s != NULL, "ai2s_create TX");

  // Rekonfiguracja wymaga wyłączonego kanału (domyślnie po create jest
  // wyłączony)
  ai2s_audio_cfg_t cfg_48k = {
      .rate = 48000, .bits = 16, .mode = 2, .frame_size = 4};
  TEST_CHECK(ai2s_reconfig(i2s, &cfg_48k) == AI2S_OK, "ai2s_reconfig 48kHz");

  TEST_CHECK(ai2s_enable(i2s) == AI2S_OK, "ai2s_enable");

  // Zapis niewyrównany do frame_size (4B) musi zwrócić AI2S_ERR_INVALID_ARG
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
 * ==================================================================== */
typedef struct {
  abuf_t buf_cmp;
  abuf_t buf_pcm;
  adec_t dec;
  ai2s_t i2s; // Opcjonalne wyjście I2S (może być NULL)
  size_t mp3_size;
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
    abuf_read_acquire(ctx->buf_pcm, &ptr, 8192, &avail);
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

  while (offset < ctx->mp3_size && !atomic_load(&ctx->abort_test)) {
    void *dst = NULL;
    size_t acquired = 0;

    abuf_write_acquire(ctx->buf_cmp, &dst, 4096, &acquired);
    if (acquired == 0) {
      abuf_wait_space(ctx->buf_cmp, 10);
      continue;
    }

    if (offset + acquired > ctx->mp3_size) {
      acquired = ctx->mp3_size - offset;
    }

    memcpy(dst, test5s_mp3_start + offset, acquired);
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
  uint8_t *pcm_scratch = malloc(8192);

  if (!pcm_scratch) {
    ESP_LOGE(TAG, "[Decoder] Brak pamieci na pcm_scratch");
    atomic_store(&ctx->abort_test, true);
    atomic_store(&ctx->consumer_done, true);
    vTaskDelete(NULL);
    return;
  }

  ESP_LOGI(TAG, "[Decoder] Start na rdzeniu %d", xPortGetCoreID());

  while (!atomic_load(&ctx->abort_test)) {
    // 1. Opróżnij cały bufor PCM (w pętli, na wypadek zawinięcia pierścienia)
    drain_pcm_buffer(ctx);

    // 2. Sprawdź warunek zakończenia
    size_t cmp_fill = 0, pcm_fill = 0;
    abuf_fill(ctx->buf_cmp, &cmp_fill);
    abuf_fill(ctx->buf_pcm, &pcm_fill);
    if (atomic_load(&ctx->producer_done) && cmp_fill == 0 && pcm_fill == 0) {
      break;
    }

    // 3. Pobierz skompresowane dane
    void *in_ptr = NULL;
    size_t in_len = 0;
    abuf_read_acquire(ctx->buf_cmp, &in_ptr, 4096, &in_len);
    if (in_len == 0) {
      abuf_wait_data(ctx->buf_cmp, 10);
      continue;
    }

    abuf_fill(ctx->buf_cmp, &cmp_fill);
    bool is_eos = atomic_load(&ctx->producer_done) && (cmp_fill == in_len);

    // 4. Zarezerwuj okno wyjściowe PCM (zero-copy lub fallback przy zawijaniu
    // bufora)
    void *out_ptr = NULL;
    size_t out_cap = 0;
    bool using_scratch = false;

    abuf_write_acquire(ctx->buf_pcm, &out_ptr, 8192, &out_cap);
    if (out_cap < 8192) {
      // Zwolnij okno zera-copy; sprawdź czy bufor jest pełny, czy tylko zawija
      // się na końcu
      abuf_write_commit(ctx->buf_pcm, 0);

      size_t total_space = 0;
      abuf_space(ctx->buf_pcm, &total_space);
      if (total_space < 8192) {
        abuf_read_release(ctx->buf_cmp, 0);
        abuf_wait_space(ctx->buf_pcm, 10);
        continue;
      }

      // Miejsce jest dostępne, ale podzielone granicą pierścienia -> użyj
      // scratch + abuf_write
      out_ptr = pcm_scratch;
      out_cap = 8192;
      using_scratch = true;
    }

    // 5. Dekoduj
    size_t consumed = 0, produced = 0;
    adec_info_t info = {0};
    adec_err_t err = adec_decode(ctx->dec, in_ptr, in_len, is_eos, &consumed,
                                 out_ptr, out_cap, &produced, &info);

    // 6. Aktualizacja buforów
    abuf_read_release(ctx->buf_cmp, consumed);

    if (using_scratch) {
      if (produced > 0) {
        size_t written = 0;
        abuf_write(ctx->buf_pcm, pcm_scratch, produced, &written);
        if (written != produced) {
          ESP_LOGE(TAG, "[Decoder] Niepelny zapis z pcm_scratch (%u/%u)",
                   (unsigned)written, (unsigned)produced);
          atomic_store(&ctx->abort_test, true);
          break;
        }
      }
    } else {
      abuf_write_commit(ctx->buf_pcm, produced);
    }

    if (err == ADEC_ERR_FORMAT_CHANGED) {
      uint8_t container_bytes = (info.bits == 24) ? 4 : (info.bits / 8);
      uint32_t new_frame_size = (uint32_t)info.channels * container_bytes;
      ESP_LOGI(TAG,
               "[Decoder] Zmiana formatu: %lu Hz, %u kan., %u bit (frame=%luB)",
               (unsigned long)info.sample_rate, info.channels, info.bits,
               (unsigned long)new_frame_size);

      if (new_frame_size > 0 && new_frame_size != ctx->pcm_frame_size) {
        drain_pcm_buffer(ctx);
        abuf_cfg_t re_pcm = {.mem = ABUF_MEM_PSRAM,
                             .capacity_bytes = 64 * 1024,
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
      atomic_store(&ctx->format_changed, true);
    } else if (err == ADEC_ERR_NO_SPACE) {
      continue;
    } else if (err != ADEC_OK) {
      ESP_LOGE(TAG, "[Decoder] Blad dekodowania: %s", adec_err_to_str(err));
      atomic_store(&ctx->abort_test, true);
      break;
    } else if (consumed == 0 && produced == 0) {
      if (is_eos) {
        // Odrzuć nieskonsumowane bajty na samym końcu pliku (np. tag ID3v1)
        abuf_read_acquire(ctx->buf_cmp, &in_ptr, cmp_fill, &in_len);
        abuf_read_release(ctx->buf_cmp, in_len);
        break;
      }
      abuf_wait_data(ctx->buf_cmp, 10);
    }

    if (produced > 0) {
      total_pcm_bytes += produced;
    }
  }

  drain_pcm_buffer(ctx);
  free(pcm_scratch);

  ESP_LOGI(TAG, "[Decoder] Zakończono. Wyprodukowano PCM: %u bajtów.",
           (unsigned)total_pcm_bytes);
  atomic_store(&ctx->consumer_done, true);
  vTaskDelete(NULL);
}

static bool test_pipeline_e2e(bool with_i2s) {
  ESP_LOGI(TAG, "=== [4/4] Test potoku E2E (with_i2s=%d) ===", with_i2s);

  test_ctx_t ctx = {0};
  ctx.mp3_size = (size_t)(test5s_mp3_end - test5s_mp3_start);
  ctx.pcm_frame_size = 4;

  TEST_CHECK(ctx.mp3_size > 0, "osadzony plik test5s.mp3 nie jest pusty");

  abuf_cfg_t cfg_cmp = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 32 * 1024, .frame_size = 1};
  abuf_cfg_t cfg_pcm = {.mem = ABUF_MEM_PSRAM,
                        .capacity_bytes = 64 * 1024,
                        .frame_size = ctx.pcm_frame_size};

  TEST_CHECK(abuf_create(&cfg_cmp, &ctx.buf_cmp) == ABUF_OK, "create buf_cmp");
  if (abuf_create(&cfg_pcm, &ctx.buf_pcm) != ABUF_OK) {
    abuf_destroy(ctx.buf_cmp);
    return false;
  }

  adec_cfg_t dec_cfg = {.codec = ADEC_CODEC_MP3};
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
        .gpio_cfg = {.mclk_gpio = GPIO_NUM_NC,
                     .bclk_gpio = TEST_I2S_BCLK_GPIO,
                     .ws_gpio = TEST_I2S_WS_GPIO,
                     .dout_gpio = TEST_I2S_DOUT_GPIO,
                     .din_gpio = GPIO_NUM_NC},
        .dma_cfg = {.dma_buf_count = 6, .dma_buf_len = 512, .auto_clear = true},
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
  xTaskCreatePinnedToCore(decoder_task, "dec_task", 4096, &ctx, 5, NULL, 1);

  int timeout =
      1500; // 15 sekund (z zapasem pod zegar I2S w czasie rzeczywistym)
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
    // Daj taskom chwilę na bezpieczne wyjście z pętli przed abuf_destroy()
    vTaskDelay(pdMS_TO_TICKS(50));
    pass = false;
  } else {
    abuf_diag_t d_cmp = {0}, d_pcm = {0};
    adec_diag_t d_dec = {0};

    abuf_get_diag(ctx.buf_cmp, &d_cmp);
    abuf_get_diag(ctx.buf_pcm, &d_pcm);
    adec_get_diag(ctx.dec, &d_dec);

    ESP_LOGI(TAG, "buf_cmp: written=%llu, read=%llu (mp3=%u)",
             (unsigned long long)d_cmp.fr_written,
             (unsigned long long)d_cmp.fr_read, (unsigned)ctx.mp3_size);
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
    if (d_cmp.fr_written != ctx.mp3_size)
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
  ok &= test_pipeline_e2e(
      false); // Szybki test dekodera bez blokowania na zegarze I2S
  ok &= test_pipeline_e2e(true); // Pełny test potoku z wyjściem DMA I2S

  ESP_LOGI(TAG, "==========================================");
  ESP_LOGI(TAG, "PODSUMOWANIE WSZYSTKICH TESTÓW: %s", ok ? "PASS" : "FAIL");
  ESP_LOGI(TAG, "==========================================");
}
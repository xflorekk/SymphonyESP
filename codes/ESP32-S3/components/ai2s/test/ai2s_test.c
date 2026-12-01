#include "abuf.h"
#include "ai2s.h"
#include "unity.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// Bezpieczne piny GPIO dla ESP32-S3 (z dala od UART0 i Octal Flash/PSRAM)
#define TEST_I2S_PORT I2S_NUM_0
#define TEST_I2S_MCLK 4
#define TEST_I2S_BCLK 5
#define TEST_I2S_WS 6
#define TEST_I2S_DOUT 7
#define TEST_I2S_DIN -1

static ai2s_cfg_t make_default_tx_cfg(void) {
  ai2s_cfg_t cfg = {
      .port = TEST_I2S_PORT,
      .role = I2S_ROLE_MASTER,
      .is_tx = true,
      .audio_cfg = {.rate = 44100, .bits = 16, .mode = 2, .frame_size = 4},
      .gpio_cfg = {.mclk_gpio = TEST_I2S_MCLK,
                   .bclk_gpio = TEST_I2S_BCLK,
                   .ws_gpio = TEST_I2S_WS,
                   .dout_gpio = TEST_I2S_DOUT,
                   .din_gpio = TEST_I2S_DIN},
      .dma_cfg = {.dma_buf_count = 4, .dma_buf_len = 256, .auto_clear = true},
  };
  return cfg;
}

/* ====================================================================
 * 1. WALIDACJA ARGUMENTÓW KONFIGURACJI
 * ==================================================================== */
TEST_CASE("ai2s: walidacja argumentow i konfiguracji audio/DMA", "[ai2s]") {
  ai2s_t i2s = (ai2s_t)0x1234;

  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_create(NULL, &i2s));
  TEST_ASSERT_NULL(i2s);

  ai2s_cfg_t cfg = make_default_tx_cfg();
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_create(&cfg, NULL));

  // Zła liczba bitów (np. 8)
  ai2s_cfg_t bad_bits = cfg;
  bad_bits.audio_cfg.bits = 8;
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_create(&bad_bits, &i2s));

  // Zły tryb kanałów (np. 3)
  ai2s_cfg_t bad_mode = cfg;
  bad_mode.audio_cfg.mode = 3;
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_create(&bad_mode, &i2s));

  // Niezgodny frame_size względem bits * mode (24-bit stereo wymaga 8 B, nie 6
  // B)
  ai2s_cfg_t bad_frame = cfg;
  bad_frame.audio_cfg.bits = 24;
  bad_frame.audio_cfg.mode = 2;
  bad_frame.audio_cfg.frame_size = 6;
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_create(&bad_frame, &i2s));

  // Zbyt mała liczba deskryptorów DMA (< 2)
  ai2s_cfg_t bad_dma = cfg;
  bad_dma.dma_cfg.dma_buf_count = 1;
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_create(&bad_dma, &i2s));

  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_destroy(NULL));
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_enable(NULL));
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG, ai2s_disable(NULL));
  TEST_ASSERT_EQUAL_STRING("OK", ai2s_err_to_str(AI2S_OK));
  TEST_ASSERT_EQUAL_STRING("FAIL", ai2s_err_to_str(AI2S_ERR_FAIL));
  TEST_ASSERT_EQUAL_STRING("UNKNOWN", ai2s_err_to_str((ai2s_err_t)-999));
}

/* ====================================================================
 * 2. CYKL ŻYCIA (ENABLE / DISABLE / DEINIT / DESTROY) I OCHRONA STANU
 * ==================================================================== */
TEST_CASE("ai2s: cykl zycia i ochrona zapisu przed enable", "[ai2s]") {
  ai2s_t i2s = NULL;
  ai2s_cfg_t cfg = make_default_tx_cfg();

  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_create(&cfg, &i2s));
  TEST_ASSERT_NOT_NULL(i2s);

  uint8_t buf[64] = {0};
  size_t written = 99;

  // Zapis na wyłączonym kanale musi zwrócić AI2S_ERR_FAIL
  TEST_ASSERT_EQUAL(AI2S_ERR_FAIL, ai2s_write(i2s, buf, sizeof(buf), &written));
  TEST_ASSERT_EQUAL(0, written);

  // Wywołanie ai2s_read na kanale TX musi zwrócić AI2S_ERR_INVALID_ARG
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG,
                    ai2s_read(i2s, buf, sizeof(buf), &written));

  // Idempotentne enable / disable
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));

  ai2s_diag_t diag = {0};
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_TRUE(diag.is_enabled);
  TEST_ASSERT_EQUAL_UINT32(1, diag.wr_err_cnt);

  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_FALSE(diag.is_enabled);

  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_deinit(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_destroy(i2s));
}

/* ====================================================================
 * 3. REKONFIGURACJA W LOCIE (44.1kHz/16b -> 48kHz/24b -> 96kHz/32b -> MONO)
 * ==================================================================== */
TEST_CASE("ai2s: rekonfiguracja czestotliwosci, glebi bitowej i trybu mono",
          "[ai2s]") {
  ai2s_t i2s = NULL;
  ai2s_cfg_t cfg = make_default_tx_cfg();
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_create(&cfg, &i2s));

  // Rekonfiguracja na włączonym kanale musi zwrócić AI2S_ERR_FAIL
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));
  ai2s_audio_cfg_t cfg_48k_24b = {
      .rate = 48000, .bits = 24, .mode = 2, .frame_size = 8};
  TEST_ASSERT_EQUAL(AI2S_ERR_FAIL, ai2s_reconfig(i2s, &cfg_48k_24b));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));

  // 1. Identyczna konfiguracja (44.1 kHz / 16-bit stereo) -> brak zmiany,
  // reconfig_cnt == 0
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_reconfig(i2s, &cfg.audio_cfg));
  ai2s_diag_t diag = {0};
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_EQUAL_UINT32(0, diag.reconfig_cnt);

  // 2. Zmiana na 48 kHz / 24-bit stereo (slot 32-bit, frame_size = 8 B)
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_reconfig(i2s, &cfg_48k_24b));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_EQUAL_UINT32(1, diag.reconfig_cnt);

  // 3. Zmiana na 96 kHz / 32-bit stereo (frame_size = 8 B)
  ai2s_audio_cfg_t cfg_96k_32b = {
      .rate = 96000, .bits = 32, .mode = 2, .frame_size = 8};
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_reconfig(i2s, &cfg_96k_32b));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_EQUAL_UINT32(2, diag.reconfig_cnt);

  // 4. Zmiana na 48 kHz / 16-bit MONO (frame_size = 2 B)
  ai2s_audio_cfg_t cfg_mono = {
      .rate = 48000, .bits = 16, .mode = 1, .frame_size = 2};
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_reconfig(i2s, &cfg_mono));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_EQUAL_UINT32(3, diag.reconfig_cnt);

  // Weryfikacja, że po rekonfiguracji kanał uruchamia się poprawnie
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_destroy(i2s));
}

/* ====================================================================
 * 4. TRANSFER DANYCH PCM Z BUFORA PSRAM (ZERO-COPY) I DIAGNOSTYKA
 * ==================================================================== */
TEST_CASE("ai2s: transfer PCM z abuf (PSRAM) i liczniki diagnostyczne",
          "[ai2s]") {
  ai2s_t i2s = NULL;
  ai2s_cfg_t cfg = make_default_tx_cfg();
  cfg.audio_cfg =
      (ai2s_audio_cfg_t){.rate = 48000, .bits = 24, .mode = 2, .frame_size = 8};
  cfg.dma_cfg = (ai2s_dma_cfg_t){
      .dma_buf_count = 4, .dma_buf_len = 256, .auto_clear = true};

  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_create(&cfg, &i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_enable(i2s));

  // Bufor PCM w PSRAM (256 ramek po 8 B = 2048 B)
  abuf_t buf_pcm = NULL;
  abuf_cfg_t bcfg = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 4096, .frame_size = 8};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&bcfg, &buf_pcm));

  void *wptr = NULL;
  size_t wacq = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(buf_pcm, &wptr, 2048, &wacq));
  TEST_ASSERT_EQUAL(2048, wacq);
  memset(wptr, 0, wacq);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(buf_pcm, wacq));

  // Odczyt zero-copy z buf_pcm bezpośrednio do ai2s_write()
  void *rptr = NULL;
  size_t racq = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(buf_pcm, &rptr, 2048, &racq));
  TEST_ASSERT_EQUAL(2048, racq);

  // Niepodzielny rozmiar (2047 B) musi zostać odrzucony
  size_t written = 0;
  TEST_ASSERT_EQUAL(AI2S_ERR_INVALID_ARG,
                    ai2s_write(i2s, rptr, 2047, &written));

  // Pełne 256 ramek (2048 B)
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_write(i2s, rptr, racq, &written));
  TEST_ASSERT_EQUAL(2048, written);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(buf_pcm, racq));

  ai2s_diag_t diag = {0};
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_EQUAL_UINT32(2048, diag.wr_bytes);
  TEST_ASSERT_EQUAL_UINT32(256, diag.wr_frames);
  TEST_ASSERT_EQUAL_UINT32(0, diag.wr_err_cnt);
  TEST_ASSERT_TRUE(diag.is_enabled);

  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_reset_diag(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_get_diag(i2s, &diag));
  TEST_ASSERT_EQUAL_UINT32(0, diag.wr_bytes);
  TEST_ASSERT_EQUAL_UINT32(0, diag.wr_frames);
  TEST_ASSERT_TRUE(diag.is_enabled);

  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_disable(i2s));
  TEST_ASSERT_EQUAL(AI2S_OK, ai2s_destroy(i2s));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(buf_pcm));
}
#include "abuf.h"
#include "unity.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* ====================================================================
 * 1. WALIDACJA ARGUMENTÓW I PODSTAWOWYCH PARAMETRÓW
 * ==================================================================== */
TEST_CASE("abuf: walidacja argumentow i granic pojemnosci", "[abuf]") {
  abuf_t b = NULL;
  abuf_cfg_t bad_zero_frame = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 64, .frame_size = 0};
  abuf_cfg_t bad_too_small = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 4, .frame_size = 4};
  abuf_cfg_t bad_mem = {
      .mem = (abuf_mem_t)99, .capacity_bytes = 64, .frame_size = 4};

  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_create(NULL, &b));
  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_create(&bad_too_small, NULL));
  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_create(&bad_zero_frame, &b));
  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_create(&bad_mem, &b));
  TEST_ASSERT_EQUAL(ABUF_ERR_TOO_SMALL, abuf_create(&bad_too_small, &b));
  TEST_ASSERT_NULL(b);

  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_destroy(NULL));
  TEST_ASSERT_EQUAL_STRING("OK", abuf_err_to_str(ABUF_OK));
  TEST_ASSERT_EQUAL_STRING("FAIL", abuf_err_to_str(ABUF_ERR_FAIL));
  TEST_ASSERT_EQUAL_STRING("UNKNOWN", abuf_err_to_str((abuf_err_t)-999));

  // Pojemność 18 B przy frame_size = 4 -> zaokrąglane w dół do 4 ramek (16 B),
  // użyteczne 3 ramki (12 B) ze względu na regułę jednej pustej ramki
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 18, .frame_size = 4};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg, &b));
  TEST_ASSERT_NOT_NULL(b);

  size_t fill = 99, space = 0, cap = 0;
  uint32_t fsize = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_fill(b, &fill));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_space(b, &space));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_capacity(b, &cap));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_frame_size(b, &fsize));

  TEST_ASSERT_EQUAL(0, fill);
  TEST_ASSERT_EQUAL(16, cap);
  TEST_ASSERT_EQUAL(12, space);
  TEST_ASSERT_EQUAL_UINT32(4, fsize);

  // Niewyrównany commit / release musi zwrócić ABUF_ERR_INVALID_ARG
  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_write_commit(b, 3));
  TEST_ASSERT_EQUAL(ABUF_ERR_INVALID_ARG, abuf_read_release(b, 2));

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(b));
}

/* ====================================================================
 * 2. ZERO-COPY ACQUIRE/COMMIT/RELEASE ORAZ KLASYCZNE ZAWIJANIE PIERŚCIENIA
 * ==================================================================== */
TEST_CASE("abuf: zero-copy acquire/commit/release i zawijanie pierscienia",
          "[abuf]") {
  abuf_t b = NULL;
  // 4 ramki po 4 B = 16 B (użyteczne 3 ramki = 12 B)
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 16, .frame_size = 4};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg, &b));

  void *wptr = NULL;
  size_t wacq = 0;

  // Zapisujemy 3 ramki (12 B - zapełnienie bufora do maksimum)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 16, &wacq));
  TEST_ASSERT_EQUAL(12, wacq);
  uint32_t *w32 = (uint32_t *)wptr;
  w32[0] = 100;
  w32[1] = 200;
  w32[2] = 300;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(b, 12));

  // Bufor pełny -> kolejne acquire musi zwrócić wacq == 0 (nie błąd)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 16, &wacq));
  TEST_ASSERT_EQUAL(0, wacq);

  // Odczytujemy 2 ramki (8 B) -> zwalniają się indeksy 0 i 1
  void *rptr = NULL;
  size_t racq = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 8, &racq));
  TEST_ASSERT_EQUAL(8, racq);
  TEST_ASSERT_EQUAL_UINT32(100, ((uint32_t *)rptr)[0]);
  TEST_ASSERT_EQUAL_UINT32(200, ((uint32_t *)rptr)[1]);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(b, 8));

  // Teraz w == 3 (koniec tablicy), r == 2 -> ciągłe miejsce od w to 1 ramka
  // (indeks 3)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 16, &wacq));
  TEST_ASSERT_EQUAL(4, wacq);
  ((uint32_t *)wptr)[0] = 400;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(b, 4));

  // Kolejny zapis zawija na indeks 0 (1 ramka, bo indeks 1 musi zostać pusty)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 16, &wacq));
  TEST_ASSERT_EQUAL(4, wacq);
  ((uint32_t *)wptr)[0] = 500;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(b, 4));

  // Odczyt ciągły od r == 2 zwraca najpierw 2 ramki (indeksy 2 i 3: 300, 400)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 16, &racq));
  TEST_ASSERT_EQUAL(8, racq);
  TEST_ASSERT_EQUAL_UINT32(300, ((uint32_t *)rptr)[0]);
  TEST_ASSERT_EQUAL_UINT32(400, ((uint32_t *)rptr)[1]);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(b, 8));

  // Kolejny odczyt zwraca zawiniętą ramkę spod indeksu 0 (500)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 16, &racq));
  TEST_ASSERT_EQUAL(4, racq);
  TEST_ASSERT_EQUAL_UINT32(500, ((uint32_t *)rptr)[0]);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(b, 4));

  size_t fill = 99;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_fill(b, &fill));
  TEST_ASSERT_EQUAL(0, fill);

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(b));
}

/* ====================================================================
 * 3. MECHANIZM BIP-BUFFER: abuf_write_wrap()
 * ==================================================================== */
TEST_CASE("abuf: Bip-Buffer abuf_write_wrap pomijanie koncowki tablicy",
          "[abuf]") {
  abuf_t b = NULL;
  // 8 ramek po 4 B = 32 B (użyteczne 7 ramek = 28 B)
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 32, .frame_size = 4};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg, &b));

  // Gdy r == 0, zawinięcie nie ma sensu i musi zwrócić ABUF_ERR_FAIL
  TEST_ASSERT_EQUAL(ABUF_ERR_FAIL, abuf_write_wrap(b));

  // Wpisujemy 6 ramek (24 B): w = 6, r = 0
  const uint32_t part1[6] = {1, 2, 3, 4, 5, 6};
  size_t written = 0, read = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write(b, part1, sizeof(part1), &written));
  TEST_ASSERT_EQUAL(24, written);

  // Odczytujemy 4 ramki (16 B): w = 6, r = 4 (na początku wolne indeksy 0..2)
  uint32_t out1[4] = {0};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read(b, out1, sizeof(out1), &read));
  TEST_ASSERT_EQUAL(16, read);
  TEST_ASSERT_EQUAL_UINT32_ARRAY(part1, out1, 4);

  // Producent potrzebuje ciągłego okna 3 ramek (12 B). Od w=6 do końca są tylko
  // 2 ramki (8 B).
  void *wptr = NULL;
  size_t wacq = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 12, &wacq));
  TEST_ASSERT_EQUAL(8, wacq);

  // Anulujemy małe okno i wykonujemy abuf_write_wrap() -> skok w: 6 -> 0
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(b, 0));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_wrap(b));

  // Ponowne wywołanie wrap gdy w < r musi zwrócić ABUF_ERR_FAIL
  TEST_ASSERT_EQUAL(ABUF_ERR_FAIL, abuf_write_wrap(b));

  // Teraz abuf_write_acquire() daje ciągłe 12 B od indeksu 0!
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 12, &wacq));
  TEST_ASSERT_EQUAL(12, wacq);
  uint32_t *w32 = (uint32_t *)wptr;
  w32[0] = 7;
  w32[1] = 8;
  w32[2] = 9;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(b, 12));

  // Sprawdzamy fill: 2 stare ramki (5, 6) + 3 nowe (7, 8, 9) = 5 ramek (20 B)
  size_t fill = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_fill(b, &fill));
  TEST_ASSERT_EQUAL(20, fill);

  // Konsument pobiera najpierw ciągły fragment do punktu wrap_frame (5, 6 -> 8
  // B)
  void *rptr = NULL;
  size_t racq = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 20, &racq));
  TEST_ASSERT_EQUAL(8, racq);
  TEST_ASSERT_EQUAL_UINT32(5, ((uint32_t *)rptr)[0]);
  TEST_ASSERT_EQUAL_UINT32(6, ((uint32_t *)rptr)[1]);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(b, 8));

  // Konsument automatycznie przeskoczył na indeks 0 i pobiera (7, 8, 9 -> 12 B)
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 20, &racq));
  TEST_ASSERT_EQUAL(12, racq);
  TEST_ASSERT_EQUAL_UINT32(7, ((uint32_t *)rptr)[0]);
  TEST_ASSERT_EQUAL_UINT32(8, ((uint32_t *)rptr)[1]);
  TEST_ASSERT_EQUAL_UINT32(9, ((uint32_t *)rptr)[2]);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(b, 12));

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_fill(b, &fill));
  TEST_ASSERT_EQUAL(0, fill);

  // Przypadek brzegowy: wrap wywołany, gdy bufor jest pusty (w == r == 3 > 0).
  // Producent w SPSC nie modyfikuje read_frame (r nadal == 3), więc dopóki
  // konsument nie wywoła abuf_read_acquire(), wolne są indeksy 0..1 (8 B).
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_wrap(b));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 16, &wacq));
  TEST_ASSERT_EQUAL(8, wacq);

  // Gdy konsument sprawdzi bufor, normalizuje r: 3 -> 0, odblokowując pełne
  // okno
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 16, &racq));
  TEST_ASSERT_EQUAL(0, racq);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_acquire(b, &wptr, 16, &wacq));
  TEST_ASSERT_EQUAL(16, wacq);
  ((uint32_t *)wptr)[0] = 999;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(b, 4));

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(b, &rptr, 16, &racq));
  TEST_ASSERT_EQUAL(4, racq);
  TEST_ASSERT_EQUAL_UINT32(999, ((uint32_t *)rptr)[0]);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(b, 4));

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(b));
}

/* ====================================================================
 * 4. REINIT, FLUSH, DIAGNOSTYKA I LICZNIKI OVERRUN/UNDERRUN
 * ==================================================================== */
TEST_CASE("abuf: reinit, flush i liczniki diagnostyczne", "[abuf]") {
  abuf_t b = NULL;
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 32, .frame_size = 4};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg, &b));

  // Próba wpisania 10 ramek do bufora mieszczącego 7 -> 3 ramki overrun
  uint32_t tx[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  uint32_t rx[10] = {0};
  size_t written = 0, read = 0;

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write(b, tx, sizeof(tx), &written));
  TEST_ASSERT_EQUAL(28, written);

  // Próba odczytania 10 ramek gdy jest 7 -> 3 ramki underrun
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read(b, rx, sizeof(rx), &read));
  TEST_ASSERT_EQUAL(28, read);
  TEST_ASSERT_EQUAL_UINT32_ARRAY(tx, rx, 7);

  abuf_diag_t diag = {0};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_get_diag(b, &diag));
  TEST_ASSERT_EQUAL_UINT64(7, diag.fr_written);
  TEST_ASSERT_EQUAL_UINT64(7, diag.fr_read);
  TEST_ASSERT_EQUAL_UINT32(7, diag.fr_hwm);
  TEST_ASSERT_EQUAL_UINT32(3, diag.fr_overrun);
  TEST_ASSERT_EQUAL_UINT32(3, diag.fr_underrun);

  // Flush zeruje fill, ale zachowuje liczniki całego życia bufora
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write(b, tx, 12, &written));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_flush(b));
  size_t fill = 99;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_fill(b, &fill));
  TEST_ASSERT_EQUAL(0, fill);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_get_diag(b, &diag));
  TEST_ASSERT_EQUAL_UINT64(10, diag.fr_written);

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_reset_diag(b));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_get_diag(b, &diag));
  TEST_ASSERT_EQUAL_UINT64(0, diag.fr_written);
  TEST_ASSERT_EQUAL_UINT32(0, diag.fr_overrun);

  // Reinit na frame_size = 8 B w ramach istniejącej alokacji (zero malloc)
  abuf_cfg_t re_cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 32, .frame_size = 8};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_reinit(b, &re_cfg));
  uint32_t fsize = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_frame_size(b, &fsize));
  TEST_ASSERT_EQUAL_UINT32(8, fsize);

  // Reinit powyżej zaalokowanego obszaru musi zwrócić ABUF_ERR_NO_MEM
  abuf_cfg_t too_big = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 256, .frame_size = 8};
  TEST_ASSERT_EQUAL(ABUF_ERR_NO_MEM, abuf_reinit(b, &too_big));

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(b));
}

/* ====================================================================
 * 5. OCHRONA PRZED USE-AFTER-FREE W abuf_destroy()
 * ==================================================================== */
typedef struct {
  abuf_t buf;
  SemaphoreHandle_t done_sem;
  bool wait_result;
} wait_test_ctx_t;

static void blocking_reader_task(void *arg) {
  wait_test_ctx_t *ctx = (wait_test_ctx_t *)arg;
  ctx->wait_result = abuf_wait_data(ctx->buf, 150);
  xSemaphoreGive(ctx->done_sem);
  vTaskDelete(NULL);
}

TEST_CASE("abuf: destroy zwraca ABUF_ERR_FAIL gdy task czeka w wait_data",
          "[abuf]") {
  abuf_t b = NULL;
  abuf_cfg_t cfg = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 64, .frame_size = 4};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg, &b));

  wait_test_ctx_t ctx = {
      .buf = b,
      .done_sem = xSemaphoreCreateBinary(),
      .wait_result = true,
  };
  TEST_ASSERT_NOT_NULL(ctx.done_sem);

  xTaskCreatePinnedToCore(blocking_reader_task, "abuf_wait_t", 4096, &ctx, 5,
                          NULL, 1);
  vTaskDelay(pdMS_TO_TICKS(30));

  // Task śpi w abuf_wait_data() -> destroy musi odmówić
  TEST_ASSERT_EQUAL(ABUF_ERR_FAIL, abuf_destroy(b));

  // Czekamy aż timeout wybudzi task i pozwoli bezpiecznie zniszczyć bufor
  TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ctx.done_sem, pdMS_TO_TICKS(500)));
  TEST_ASSERT_FALSE(ctx.wait_result);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(b));

  vSemaphoreDelete(ctx.done_sem);
}

/* ====================================================================
 * 6. TEST DWÓCH BUFORÓW SPSC (SRAM + PSRAM) NA DWÓCH RDZENIACH (ZERO-COPY)
 *    Stage 1 (CPU0) -> buf_raw [SRAM, 1B] -> Stage 2 (CPU1)
 *                   -> buf_pcm [PSRAM, 4B + wrap] -> Stage 3 (CPU0)
 * ==================================================================== */
#define DUAL_TEST_WORDS 50000U
#define DUAL_TEST_BYTES (DUAL_TEST_WORDS * sizeof(uint32_t))

typedef struct {
  abuf_t buf_raw; // SRAM, frame_size = 1
  abuf_t buf_pcm; // PSRAM, frame_size = 4 (testuje cache C2M/M2C i wrap)

  _Atomic bool stage1_done;
  _Atomic bool stage2_done;
  _Atomic bool mismatch_found;
  uint32_t verified_words;

  SemaphoreHandle_t sem_s1;
  SemaphoreHandle_t sem_s2;
  SemaphoreHandle_t sem_s3;
} dual_buf_ctx_t;

// Producent strumienia bajtów na CPU 0 (nieregularne paczki 137 / 509 / 1021 B)
static void stage1_producer_task(void *arg) {
  dual_buf_ctx_t *ctx = (dual_buf_ctx_t *)arg;
  const size_t chunk_sizes[3] = {137, 509, 1021};
  size_t total_sent = 0;
  size_t step = 0;

  while (total_sent < DUAL_TEST_BYTES) {
    size_t req = chunk_sizes[step % 3];
    if (total_sent + req > DUAL_TEST_BYTES) {
      req = DUAL_TEST_BYTES - total_sent;
    }

    void *ptr = NULL;
    size_t acq = 0;
    abuf_write_acquire(ctx->buf_raw, &ptr, req, &acq);
    if (acq == 0) {
      abuf_wait_space(ctx->buf_raw, 10);
      continue;
    }

    uint8_t *dst = (uint8_t *)ptr;
    for (size_t i = 0; i < acq; i++) {
      size_t byte_pos = total_sent + i;
      uint32_t word_val = (uint32_t)(byte_pos / 4);
      uint32_t shift = (uint32_t)((byte_pos % 4) * 8);
      dst[i] = (uint8_t)((word_val >> shift) & 0xFFU);
    }

    abuf_write_commit(ctx->buf_raw, acq);
    total_sent += acq;
    step++;
  }

  atomic_store(&ctx->stage1_done, true);
  xSemaphoreGive(ctx->sem_s1);
  vTaskDelete(NULL);
}

// Pośrednik na CPU 1: czyta bajty z buf_raw (SRAM) i wpisuje ramki 4B do
// buf_pcm (PSRAM)
static void stage2_bridge_task(void *arg) {
  dual_buf_ctx_t *ctx = (dual_buf_ctx_t *)arg;
  const size_t target_window = 256; // 64 ramki po 4 B
  uint8_t rem[4] = {0};
  size_t rem_len = 0;

  while (true) {
    size_t fill = 0;
    abuf_fill(ctx->buf_raw, &fill);
    if (fill == 0) {
      if (atomic_load(&ctx->stage1_done)) {
        break;
      }
      abuf_wait_data(ctx->buf_raw, 10);
      continue;
    }

    // Zarezerwuj ciągłe okno 256 B w buf_pcm z wykorzystaniem abuf_write_wrap()
    void *out_ptr = NULL;
    size_t out_cap = 0;
    abuf_write_acquire(ctx->buf_pcm, &out_ptr, target_window, &out_cap);
    if (out_cap < target_window) {
      abuf_write_commit(ctx->buf_pcm, 0);
      if (abuf_write_wrap(ctx->buf_pcm) == ABUF_OK) {
        continue;
      }
      abuf_wait_space(ctx->buf_pcm, 10);
      continue;
    }

    void *in_ptr = NULL;
    size_t in_acq = 0;
    size_t max_in = target_window - rem_len;
    abuf_read_acquire(ctx->buf_raw, &in_ptr, max_in, &in_acq);
    if (in_acq == 0) {
      abuf_write_commit(ctx->buf_pcm, 0);
      abuf_wait_data(ctx->buf_raw, 10);
      continue;
    }

    const uint8_t *src = (const uint8_t *)in_ptr;
    uint8_t *dst = (uint8_t *)out_ptr;
    size_t src_off = 0;
    size_t dst_off = 0;

    // Dokończ niepełne słowo z poprzedniego okna (jeśli było)
    if (rem_len > 0) {
      size_t need = 4 - rem_len;
      if (in_acq < need) {
        memcpy(rem + rem_len, src, in_acq);
        rem_len += in_acq;
        abuf_read_release(ctx->buf_raw, in_acq);
        abuf_write_commit(ctx->buf_pcm, 0);
        continue;
      }
      memcpy(dst, rem, rem_len);
      memcpy(dst + rem_len, src, need);
      src_off += need;
      dst_off += 4;
      rem_len = 0;
    }

    // Przepisz pełne ramki 4B do buf_pcm
    size_t full_bytes = ((in_acq - src_off) / 4) * 4;
    if (full_bytes > 0) {
      memcpy(dst + dst_off, src + src_off, full_bytes);
      src_off += full_bytes;
      dst_off += full_bytes;
    }

    // Zachowaj ogon 1..3 B do następnej iteracji
    size_t tail = in_acq - src_off;
    if (tail > 0) {
      memcpy(rem, src + src_off, tail);
      rem_len = tail;
    }

    abuf_read_release(ctx->buf_raw, in_acq);
    abuf_write_commit(ctx->buf_pcm, dst_off);
  }

  atomic_store(&ctx->stage2_done, true);
  xSemaphoreGive(ctx->sem_s2);
  vTaskDelete(NULL);
}

// Konsument końcowy na CPU 0: weryfikuje ciągłość 50 000 słów z PSRAM
static void stage3_consumer_task(void *arg) {
  dual_buf_ctx_t *ctx = (dual_buf_ctx_t *)arg;
  uint32_t expected = 0;

  while (true) {
    void *in_ptr = NULL;
    size_t in_acq = 0;
    abuf_read_acquire(ctx->buf_pcm, &in_ptr, 1024, &in_acq);
    if (in_acq == 0) {
      if (atomic_load(&ctx->stage2_done)) {
        size_t fill = 0;
        abuf_fill(ctx->buf_pcm, &fill);
        if (fill == 0) {
          break;
        }
      }
      abuf_wait_data(ctx->buf_pcm, 10);
      continue;
    }

    const uint32_t *words = (const uint32_t *)in_ptr;
    size_t count = in_acq / sizeof(uint32_t);
    for (size_t i = 0; i < count; i++) {
      if (words[i] != expected) {
        atomic_store(&ctx->mismatch_found, true);
      }
      expected++;
    }

    abuf_read_release(ctx->buf_pcm, in_acq);
  }

  ctx->verified_words = expected;
  xSemaphoreGive(ctx->sem_s3);
  vTaskDelete(NULL);
}

TEST_CASE("abuf: praca dwoch buforow SPSC (SRAM + PSRAM) na dwoch rdzeniach",
          "[abuf]") {
  dual_buf_ctx_t ctx = {0};

  abuf_cfg_t cfg_raw = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 2048, .frame_size = 1};
  // 4100 B nie jest wielokrotnością 256 B -> wymusza wielokrotne
  // abuf_write_wrap()
  abuf_cfg_t cfg_pcm = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 4100, .frame_size = 4};

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg_raw, &ctx.buf_raw));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg_pcm, &ctx.buf_pcm));

  ctx.sem_s1 = xSemaphoreCreateBinary();
  ctx.sem_s2 = xSemaphoreCreateBinary();
  ctx.sem_s3 = xSemaphoreCreateBinary();
  TEST_ASSERT_NOT_NULL(ctx.sem_s1);
  TEST_ASSERT_NOT_NULL(ctx.sem_s2);
  TEST_ASSERT_NOT_NULL(ctx.sem_s3);

  xTaskCreatePinnedToCore(stage1_producer_task, "s1_prod", 4096, &ctx, 5, NULL,
                          0);
  xTaskCreatePinnedToCore(stage2_bridge_task, "s2_bridge", 4096, &ctx, 5, NULL,
                          1);
  xTaskCreatePinnedToCore(stage3_consumer_task, "s3_cons", 4096, &ctx, 5, NULL,
                          0);

  TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ctx.sem_s1, pdMS_TO_TICKS(5000)));
  TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ctx.sem_s2, pdMS_TO_TICKS(5000)));
  TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ctx.sem_s3, pdMS_TO_TICKS(5000)));

  TEST_ASSERT_FALSE(atomic_load(&ctx.mismatch_found));
  TEST_ASSERT_EQUAL_UINT32(DUAL_TEST_WORDS, ctx.verified_words);

  abuf_diag_t d_raw = {0}, d_pcm = {0};
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_get_diag(ctx.buf_raw, &d_raw));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_get_diag(ctx.buf_pcm, &d_pcm));
  TEST_ASSERT_EQUAL_UINT64(DUAL_TEST_BYTES, d_raw.fr_written);
  TEST_ASSERT_EQUAL_UINT64(DUAL_TEST_BYTES, d_raw.fr_read);
  TEST_ASSERT_EQUAL_UINT64(DUAL_TEST_WORDS, d_pcm.fr_written);
  TEST_ASSERT_EQUAL_UINT64(DUAL_TEST_WORDS, d_pcm.fr_read);

  vSemaphoreDelete(ctx.sem_s1);
  vSemaphoreDelete(ctx.sem_s2);
  vSemaphoreDelete(ctx.sem_s3);
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(ctx.buf_raw));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(ctx.buf_pcm));
}
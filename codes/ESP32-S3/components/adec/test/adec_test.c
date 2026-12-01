#include "abuf.h"
#include "adec.h"
#include "unity.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* ====================================================================
 * HELPER: Budowa prawidłowego nagłówka RIFF/WAVE (44 B) w pamięci
 * ==================================================================== */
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

static void build_wav_header(uint8_t dst[44], uint32_t sample_rate,
                             uint16_t channels, uint16_t bits_per_sample,
                             uint32_t pcm_data_bytes) {
  uint16_t block_align = (uint16_t)(channels * (bits_per_sample / 8));
  uint32_t byte_rate = sample_rate * block_align;

  memcpy(dst + 0, "RIFF", 4);
  write_le32(dst + 4, 36U + pcm_data_bytes);
  memcpy(dst + 8, "WAVE", 4);
  memcpy(dst + 12, "fmt ", 4);
  write_le32(dst + 16, 16U); // PCM fmt chunk size
  write_le16(dst + 20, 1U);  // Format = PCM
  write_le16(dst + 22, channels);
  write_le32(dst + 24, sample_rate);
  write_le32(dst + 28, byte_rate);
  write_le16(dst + 32, block_align);
  write_le16(dst + 34, bits_per_sample);
  memcpy(dst + 36, "data", 4);
  write_le32(dst + 40, pcm_data_bytes);
}

/* ====================================================================
 * 1. WALIDACJA ARGUMENTÓW, CYKL ŻYCIA I REINIT
 * ==================================================================== */
TEST_CASE("adec: walidacja argumentow, cykl zycia i reinit", "[adec]") {
  adec_t dec = (adec_t)0x1234;
  adec_cfg_t bad_codec = {.codec = (adec_codec_t)99};

  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_create(NULL, &dec));
  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_create(&bad_codec, NULL));
  TEST_ASSERT_EQUAL(ADEC_ERR_NOT_SUPPORTED, adec_create(&bad_codec, &dec));
  TEST_ASSERT_NULL(dec);

  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_destroy(NULL));
  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_reset(NULL));
  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_get_info(NULL, NULL));
  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_get_diag(NULL, NULL));

  TEST_ASSERT_EQUAL_STRING("OK", adec_err_to_str(ADEC_OK));
  TEST_ASSERT_EQUAL_STRING("FORMAT_CHANGED",
                           adec_err_to_str(ADEC_ERR_FORMAT_CHANGED));
  TEST_ASSERT_EQUAL_STRING("NO_SPACE", adec_err_to_str(ADEC_ERR_NO_SPACE));
  TEST_ASSERT_EQUAL_STRING("UNKNOWN", adec_err_to_str((adec_err_t)-999));

  adec_cfg_t cfg_flac = {.codec = ADEC_CODEC_FLAC};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_create(&cfg_flac, &dec));
  TEST_ASSERT_NOT_NULL(dec);

  adec_info_t info = {.sample_rate = 48000, .channels = 2, .bits = 24};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_get_info(dec, &info));
  TEST_ASSERT_EQUAL_UINT32(0, info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(0, info.channels);
  TEST_ASSERT_EQUAL_UINT8(0, info.bits);

  // Reinicjalizacja na inny kodek bez alokacji struktury zewnętrznej
  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_reinit(NULL, &cfg_flac));
  TEST_ASSERT_EQUAL(ADEC_ERR_INVALID_ARG, adec_reinit(dec, NULL));
  TEST_ASSERT_EQUAL(ADEC_ERR_NOT_SUPPORTED, adec_reinit(dec, &bad_codec));

  adec_cfg_t cfg_wav = {.codec = ADEC_CODEC_WAV};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_reinit(dec, &cfg_wav));
  TEST_ASSERT_EQUAL(ADEC_OK, adec_reset(dec));
  TEST_ASSERT_EQUAL(ADEC_OK, adec_destroy(dec));
}

/* ====================================================================
 * 2. DEKODOWANIE 16-BIT STEREO (44.1 kHz) + DIAGNOSTYKA
 * ==================================================================== */
TEST_CASE("adec: dekodowanie WAV 16-bit 44.1kHz stereo i diagnostyka",
          "[adec]") {
  adec_t dec = NULL;
  adec_cfg_t cfg = {.codec = ADEC_CODEC_WAV};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_create(&cfg, &dec));

  // 32 ramki stereo 16-bit = 128 B PCM + 44 B nagłówka = 172 B
  enum { NUM_FRAMES = 32, PCM_BYTES = NUM_FRAMES * 4 };
  uint8_t wav_buf[44 + PCM_BYTES] = {0};
  build_wav_header(wav_buf, 44100, 2, 16, PCM_BYTES);

  for (size_t i = 0; i < NUM_FRAMES; i++) {
    int16_t left = (int16_t)(1000 + i * 10);
    int16_t right = (int16_t)(-1000 - i * 10);
    write_le16(&wav_buf[44 + i * 4 + 0], (uint16_t)left);
    write_le16(&wav_buf[44 + i * 4 + 2], (uint16_t)right);
  }

  uint8_t pcm_out[512] = {0};
  size_t consumed = 0, produced = 0;
  adec_info_t new_info = {0};

  // Pierwsze wywołanie musi zgłosić ADEC_ERR_FORMAT_CHANGED i zwrócić pierwszą
  // paczkę
  adec_err_t err = adec_decode(dec, wav_buf, sizeof(wav_buf), true, &consumed,
                               pcm_out, sizeof(pcm_out), &produced, &new_info);
  TEST_ASSERT_EQUAL(ADEC_ERR_FORMAT_CHANGED, err);
  TEST_ASSERT_EQUAL_UINT32(44100, new_info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(2, new_info.channels);
  TEST_ASSERT_EQUAL_UINT8(16, new_info.bits);
  TEST_ASSERT_GREATER_THAN(0, produced);

  // Jeśli dekoder przetworzył dane w kilku krokach, dokończ resztę strumienia
  size_t total_consumed = consumed;
  size_t total_produced = produced;
  while (total_consumed < sizeof(wav_buf)) {
    size_t c = 0, p = 0;
    err = adec_decode(dec, wav_buf + total_consumed,
                      sizeof(wav_buf) - total_consumed, true, &c,
                      pcm_out + total_produced,
                      sizeof(pcm_out) - total_produced, &p, NULL);
    TEST_ASSERT_EQUAL(ADEC_OK, err);
    if (c == 0 && p == 0) {
      break;
    }
    total_consumed += c;
    total_produced += p;
  }

  TEST_ASSERT_EQUAL(sizeof(wav_buf), total_consumed);
  TEST_ASSERT_EQUAL(PCM_BYTES, total_produced);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(&wav_buf[44], pcm_out, PCM_BYTES);

  // Weryfikacja adec_get_info oraz adec_get_diag
  adec_info_t cur_info = {0};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_get_info(dec, &cur_info));
  TEST_ASSERT_EQUAL_UINT32(44100, cur_info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(2, cur_info.channels);
  TEST_ASSERT_EQUAL_UINT8(16, cur_info.bits);

  adec_diag_t diag = {0};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_get_diag(dec, &diag));
  TEST_ASSERT_EQUAL_UINT64(sizeof(wav_buf), diag.bytes_in);
  TEST_ASSERT_EQUAL_UINT64(PCM_BYTES, diag.bytes_out);
  TEST_ASSERT_EQUAL_UINT32(0, diag.errors);
  TEST_ASSERT_GREATER_THAN_UINT32(0, diag.frames_decoded);

  TEST_ASSERT_EQUAL(ADEC_OK, adec_reset_diag(dec));
  TEST_ASSERT_EQUAL(ADEC_OK, adec_get_diag(dec, &diag));
  TEST_ASSERT_EQUAL_UINT64(0, diag.bytes_in);
  TEST_ASSERT_EQUAL_UINT64(0, diag.bytes_out);
  TEST_ASSERT_EQUAL_UINT32(0, diag.frames_decoded);

  TEST_ASSERT_EQUAL(ADEC_OK, adec_destroy(dec));
}

/* ====================================================================
 * 3. DEKODOWANIE 24-BIT STEREO (48 kHz) -> KONWERSJA 32-BIT LEFT-JUSTIFIED
 * ==================================================================== */
TEST_CASE("adec: konwersja 24-bit na 32-bit left-justified (in-place)",
          "[adec]") {
  adec_t dec = NULL;
  adec_cfg_t cfg = {.codec = ADEC_CODEC_WAV};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_create(&cfg, &dec));

  // 16 ramek stereo 24-bit: wejście = 16 * 6 B = 96 B, wyjście po konwersji =
  // 16 * 8 B = 128 B
  enum {
    NUM_FRAMES = 16,
    IN_PCM_BYTES = NUM_FRAMES * 6,
    OUT_PCM_BYTES = NUM_FRAMES * 8
  };
  uint8_t wav_buf[44 + IN_PCM_BYTES] = {0};
  build_wav_header(wav_buf, 48000, 2, 24, IN_PCM_BYTES);

  // Wpisujemy charakterystyczne próbki 24-bit little-endian: [B0, B1, B2]
  for (size_t s = 0; s < NUM_FRAMES * 2; s++) {
    uint8_t b0 = (uint8_t)(0x10U + s);
    uint8_t b1 = (uint8_t)(0x40U + s);
    uint8_t b2 = (uint8_t)(0x80U + s);
    wav_buf[44 + s * 3 + 0] = b0;
    wav_buf[44 + s * 3 + 1] = b1;
    wav_buf[44 + s * 3 + 2] = b2;
  }

  uint32_t out_words[NUM_FRAMES * 2] = {0};
  size_t total_consumed = 0;
  size_t total_produced = 0;
  bool got_format_change = false;

  while (total_consumed < sizeof(wav_buf)) {
    size_t c = 0, p = 0;
    adec_info_t info = {0};
    adec_err_t err = adec_decode(dec, wav_buf + total_consumed,
                                 sizeof(wav_buf) - total_consumed, true, &c,
                                 (uint8_t *)out_words + total_produced,
                                 sizeof(out_words) - total_produced, &p, &info);

    if (err == ADEC_ERR_FORMAT_CHANGED) {
      got_format_change = true;
      TEST_ASSERT_EQUAL_UINT32(48000, info.sample_rate);
      TEST_ASSERT_EQUAL_UINT8(2, info.channels);
      TEST_ASSERT_EQUAL_UINT8(24, info.bits);
    } else {
      TEST_ASSERT_EQUAL(ADEC_OK, err);
    }

    if (c == 0 && p == 0) {
      break;
    }
    total_consumed += c;
    total_produced += p;
  }

  TEST_ASSERT_TRUE(got_format_change);
  TEST_ASSERT_EQUAL(sizeof(wav_buf), total_consumed);
  TEST_ASSERT_EQUAL(OUT_PCM_BYTES, total_produced);

  // Sprawdzamy wyrównanie do lewej (24 bity w górnych 3 bajtach słowa 32-bit,
  // LSB = 0x00)
  for (size_t s = 0; s < NUM_FRAMES * 2; s++) {
    uint32_t b0 = (uint32_t)(0x10U + s);
    uint32_t b1 = (uint32_t)(0x40U + s);
    uint32_t b2 = (uint32_t)(0x80U + s);
    uint32_t expected = (b2 << 24) | (b1 << 16) | (b0 << 8);
    TEST_ASSERT_EQUAL_HEX32(expected, out_words[s]);
  }

  TEST_ASSERT_EQUAL(ADEC_OK, adec_destroy(dec));
}

/* ====================================================================
 * 4. OBSŁUGA ADEC_ERR_NO_SPACE (ZA MAŁY BUFOR WYJŚCIOWY) I DATA_LACK
 * ==================================================================== */
TEST_CASE("adec: obsluga NO_SPACE bez utraty danych i niepelny naglowek",
          "[adec]") {
  adec_t dec = NULL;
  adec_cfg_t cfg = {.codec = ADEC_CODEC_WAV};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_create(&cfg, &dec));

  enum {
    NUM_FRAMES = 16,
    IN_PCM_BYTES = NUM_FRAMES * 6,
    OUT_PCM_BYTES = NUM_FRAMES * 8
  };
  uint8_t wav_buf[44 + IN_PCM_BYTES] = {0};
  build_wav_header(wav_buf, 48000, 2, 24, IN_PCM_BYTES);
  memset(&wav_buf[44], 0x5A, IN_PCM_BYTES);

  uint8_t out_buf[256] = {0};
  size_t offset = 0;
  size_t consumed = 999, produced = 999;

  // 1. Fragment nagłówka (16 B z 44 B, eos = false) -> brak błędu, 0
  // wyprodukowanych bajtów
  TEST_ASSERT_EQUAL(ADEC_OK,
                    adec_decode(dec, wav_buf, 16, false, &consumed, out_buf,
                                sizeof(out_buf), &produced, NULL));
  TEST_ASSERT_EQUAL(0, produced);
  offset += consumed;

  // 2. Za małe okno wyjściowe (4 B -> safe_out_cap = 3 B < 6 B jednej ramki
  // stereo 24-bit) Dekoder musi zwrócić ADEC_ERR_NO_SPACE i nie stracić próbek
  // PCM
  consumed = 999;
  produced = 999;
  adec_err_t err = adec_decode(dec, wav_buf + offset, sizeof(wav_buf) - offset,
                               true, &consumed, out_buf, 4, &produced, NULL);
  TEST_ASSERT_EQUAL(ADEC_ERR_NO_SPACE, err);
  TEST_ASSERT_EQUAL(0, produced);
  offset += consumed;

  // 3. Ponowienie z odpowiednim oknem wyjściowym musi przetworzyć cały strumień
  size_t total_produced = 0;
  while (offset < sizeof(wav_buf)) {
    size_t c = 0, p = 0;
    err = adec_decode(dec, wav_buf + offset, sizeof(wav_buf) - offset, true, &c,
                      out_buf + total_produced,
                      sizeof(out_buf) - total_produced, &p, NULL);
    TEST_ASSERT_TRUE(err == ADEC_OK || err == ADEC_ERR_FORMAT_CHANGED);
    if (c == 0 && p == 0) {
      break;
    }
    offset += c;
    total_produced += p;
  }

  TEST_ASSERT_EQUAL(sizeof(wav_buf), offset);
  TEST_ASSERT_EQUAL(OUT_PCM_BYTES, total_produced);

  TEST_ASSERT_EQUAL(ADEC_OK, adec_destroy(dec));
}

/* ====================================================================
 * 5. ZMIANA FORMATU PO adec_reset() (24-BIT/48kHz -> 16-BIT/44.1kHz)
 * ==================================================================== */
TEST_CASE("adec: reset miedzy utworami o roznych formatach", "[adec]") {
  adec_t dec = NULL;
  adec_cfg_t cfg = {.codec = ADEC_CODEC_WAV};
  TEST_ASSERT_EQUAL(ADEC_OK, adec_create(&cfg, &dec));

  uint8_t wav24[44 + 6 * 8] = {0};
  build_wav_header(wav24, 48000, 2, 24, 6 * 8);

  uint8_t wav16[44 + 4 * 8] = {0};
  build_wav_header(wav16, 44100, 2, 16, 4 * 8);

  uint8_t out[256] = {0};
  size_t c = 0, p = 0;
  adec_info_t info = {0};

  // Utwór 1: 24-bit / 48 kHz
  TEST_ASSERT_EQUAL(ADEC_ERR_FORMAT_CHANGED,
                    adec_decode(dec, wav24, sizeof(wav24), true, &c, out,
                                sizeof(out), &p, &info));
  TEST_ASSERT_EQUAL_UINT32(48000, info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(24, info.bits);

  // Reset przed drugim utworem musi wyzerować dec->info
  TEST_ASSERT_EQUAL(ADEC_OK, adec_reset(dec));
  TEST_ASSERT_EQUAL(ADEC_OK, adec_get_info(dec, &info));
  TEST_ASSERT_EQUAL_UINT32(0, info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(0, info.bits);

  // Utwór 2: 16-bit / 44.1 kHz -> musi ponownie zgłosić FORMAT_CHANGED
  TEST_ASSERT_EQUAL(ADEC_ERR_FORMAT_CHANGED,
                    adec_decode(dec, wav16, sizeof(wav16), true, &c, out,
                                sizeof(out), &p, &info));
  TEST_ASSERT_EQUAL_UINT32(44100, info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(16, info.bits);

  TEST_ASSERT_EQUAL(ADEC_OK, adec_destroy(dec));
}

/* ====================================================================
 * 6. INTEGRACJA ZERO-COPY: abuf (SRAM) -> adec -> abuf (PSRAM + reinit)
 * ==================================================================== */
TEST_CASE("adec: integracja zero-copy z dwoma buforami abuf", "[adec]") {
  abuf_t buf_cmp = NULL;
  abuf_t buf_pcm = NULL;
  adec_t dec = NULL;

  abuf_cfg_t cfg_cmp = {
      .mem = ABUF_MEM_INTERNAL, .capacity_bytes = 2048, .frame_size = 1};
  abuf_cfg_t cfg_pcm = {
      .mem = ABUF_MEM_PSRAM, .capacity_bytes = 4096, .frame_size = 4};
  adec_cfg_t cfg_dec = {.codec = ADEC_CODEC_WAV};

  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg_cmp, &buf_cmp));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_create(&cfg_pcm, &buf_pcm));
  TEST_ASSERT_EQUAL(ADEC_OK, adec_create(&cfg_dec, &dec));

  // Przygotuj 128 ramek stereo 24-bit (768 B raw -> 1024 B PCM po konwersji)
  enum { NUM_FRAMES = 128, IN_PCM = NUM_FRAMES * 6, OUT_PCM = NUM_FRAMES * 8 };
  uint8_t wav_stream[44 + IN_PCM] = {0};
  build_wav_header(wav_stream, 48000, 2, 24, IN_PCM);

  for (size_t s = 0; s < NUM_FRAMES * 2; s++) {
    wav_stream[44 + s * 3 + 0] = (uint8_t)(s & 0xFFU);
    wav_stream[44 + s * 3 + 1] = (uint8_t)((s >> 8) & 0xFFU);
    wav_stream[44 + s * 3 + 2] = 0x7FU;
  }

  // Wpisz cały strumień do buf_cmp zero-copy
  void *wptr = NULL;
  size_t wacq = 0;
  TEST_ASSERT_EQUAL(
      ABUF_OK, abuf_write_acquire(buf_cmp, &wptr, sizeof(wav_stream), &wacq));
  TEST_ASSERT_EQUAL(sizeof(wav_stream), wacq);
  memcpy(wptr, wav_stream, sizeof(wav_stream));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(buf_cmp, sizeof(wav_stream)));

  // Pętla dekodowania zero-copy: buf_cmp -> adec_decode -> buf_pcm
  uint32_t pcm_frame_size = 4;
  bool format_changed = false;

  while (true) {
    size_t fill = 0;
    abuf_fill(buf_cmp, &fill);
    if (fill == 0) {
      break;
    }

    void *in_ptr = NULL;
    size_t in_len = 0;
    TEST_ASSERT_EQUAL(ABUF_OK,
                      abuf_read_acquire(buf_cmp, &in_ptr, 2048, &in_len));

    void *out_ptr = NULL;
    size_t out_cap = 0;
    TEST_ASSERT_EQUAL(ABUF_OK,
                      abuf_write_acquire(buf_pcm, &out_ptr, 2048, &out_cap));

    size_t consumed = 0, produced = 0;
    adec_info_t info = {0};
    adec_err_t err = adec_decode(dec, in_ptr, in_len, true, &consumed, out_ptr,
                                 out_cap, &produced, &info);

    TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(buf_cmp, consumed));

    if (err == ADEC_ERR_FORMAT_CHANGED) {
      TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(buf_pcm, 0));
      uint8_t container = (info.bits == 24) ? 4 : (info.bits / 8);
      pcm_frame_size = (uint32_t)info.channels * container;

      abuf_cfg_t re_pcm = {.mem = ABUF_MEM_PSRAM,
                           .capacity_bytes = 4096,
                           .frame_size = pcm_frame_size};
      TEST_ASSERT_EQUAL(ABUF_OK, abuf_reinit(buf_pcm, &re_pcm));

      if (produced > 0) {
        void *new_out = NULL;
        size_t new_cap = 0;
        TEST_ASSERT_EQUAL(
            ABUF_OK, abuf_write_acquire(buf_pcm, &new_out, produced, &new_cap));
        if (new_out != out_ptr) {
          memmove(new_out, out_ptr, produced);
        }
        TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(buf_pcm, produced));
      }
      format_changed = true;
    } else {
      TEST_ASSERT_EQUAL(ADEC_OK, err);
      TEST_ASSERT_EQUAL(ABUF_OK, abuf_write_commit(buf_pcm, produced));
      if (consumed == 0 && produced == 0) {
        break;
      }
    }
  }

  TEST_ASSERT_TRUE(format_changed);
  TEST_ASSERT_EQUAL_UINT32(8, pcm_frame_size);

  // Konsument odczytuje wynik z PSRAM (buf_pcm) i sprawdza próbki
  void *rptr = NULL;
  size_t racq = 0;
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_acquire(buf_pcm, &rptr, 2048, &racq));
  TEST_ASSERT_EQUAL(OUT_PCM, racq);

  const uint32_t *samples = (const uint32_t *)rptr;
  for (size_t s = 0; s < NUM_FRAMES * 2; s++) {
    uint32_t expected = (0x7FU << 24) | (((uint32_t)(s >> 8) & 0xFFU) << 16) |
                        (((uint32_t)(s & 0xFFU)) << 8);
    TEST_ASSERT_EQUAL_HEX32(expected, samples[s]);
  }
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_read_release(buf_pcm, racq));

  TEST_ASSERT_EQUAL(ADEC_OK, adec_destroy(dec));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(buf_pcm));
  TEST_ASSERT_EQUAL(ABUF_OK, abuf_destroy(buf_cmp));
}
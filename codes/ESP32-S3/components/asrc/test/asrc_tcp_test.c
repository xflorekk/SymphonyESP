/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "asrc_tcp.h"
#include "pipeline.h"
#include "unity.h"

#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define TEST_TCP_I2S_PORT I2S_NUM_0
#define TEST_TCP_I2S_MCLK 4
#define TEST_TCP_I2S_BCLK 5
#define TEST_TCP_I2S_WS 6
#define TEST_TCP_I2S_DOUT 7
#define TEST_TCP_I2S_DIN -1

/* ====================================================================
 * Helpery: inicjalizacja lwIP loopback, generator WAV i task nadawcy
 * ==================================================================== */

static void ensure_lwip_initialized(void) {
  esp_err_t err = esp_netif_init();
  TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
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

static size_t build_test_wav(uint8_t *dst, size_t cap, uint32_t rate,
                             uint16_t ch, uint16_t bits, uint32_t frames) {
  uint16_t bps = bits / 8U;
  uint16_t align = ch * bps;
  uint32_t data_bytes = frames * align;
  size_t total = 44U + data_bytes;
  if (!dst || cap < total) {
    return 0;
  }

  memcpy(dst + 0, "RIFF", 4);
  write_le32(dst + 4, 36U + data_bytes);
  memcpy(dst + 8, "WAVE", 4);
  memcpy(dst + 12, "fmt ", 4);
  write_le32(dst + 16, 16U);
  write_le16(dst + 20, 1U);
  write_le16(dst + 22, ch);
  write_le32(dst + 24, rate);
  write_le32(dst + 28, rate * align);
  write_le16(dst + 32, align);
  write_le16(dst + 34, bits);
  memcpy(dst + 36, "data", 4);
  write_le32(dst + 40, data_bytes);

  for (uint32_t i = 0; i < data_bytes; i++) {
    dst[44U + i] = (uint8_t)((i & 0x0FU) + 1U);
  }
  return total;
}

typedef struct {
  uint16_t port;
  const uint8_t *payload;
  size_t payload_len;
  size_t chunk_size;
  uint32_t chunk_delay_ms;
  _Atomic bool done;
  _Atomic bool success;
} tcp_client_sender_ctx_t;

static void tcp_loopback_sender_task(void *arg) {
  tcp_client_sender_ctx_t *c = (tcp_client_sender_ctx_t *)arg;

  /* Dajemy serwerowi ESP32 krótką chwilę na wywołanie bind()/listen() */
  vTaskDelay(pdMS_TO_TICKS(30));

  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (fd < 0) {
    atomic_store(&c->done, true);
    vTaskDelete(NULL);
    return;
  }

  struct sockaddr_in dst = {
      .sin_family = AF_INET,
      .sin_port = htons(c->port),
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };

  if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
    close(fd);
    atomic_store(&c->done, true);
    vTaskDelete(NULL);
    return;
  }

  size_t sent = 0;
  bool ok = true;
  while (sent < c->payload_len) {
    size_t rem = c->payload_len - sent;
    size_t step =
        (c->chunk_size > 0U && rem > c->chunk_size) ? c->chunk_size : rem;
    ssize_t w = send(fd, c->payload + sent, step, 0);
    if (w <= 0) {
      ok = false;
      break;
    }
    sent += (size_t)w;
    if (c->chunk_delay_ms > 0U) {
      vTaskDelay(pdMS_TO_TICKS(c->chunk_delay_ms));
    }
  }

  shutdown(fd, SHUT_WR);
  close(fd);

  atomic_store(&c->success, ok);
  atomic_store(&c->done, true);
  vTaskDelete(NULL);
}

typedef struct {
  _Atomic bool got_eos;
  _Atomic bool got_error;
  adec_info_t last_info;
} tcp_pipe_tracker_t;

static void tcp_pipe_evt_cb(const pipeline_event_t *evt, void *user_ctx) {
  tcp_pipe_tracker_t *tr = (tcp_pipe_tracker_t *)user_ctx;
  if (!tr || !evt) {
    return;
  }
  if (evt->type == PIPE_EVT_FORMAT_CHANGED) {
    tr->last_info = evt->info;
  } else if (evt->type == PIPE_EVT_EOS) {
    atomic_store(&tr->got_eos, true);
  } else if (evt->type == PIPE_EVT_ERROR) {
    atomic_store(&tr->got_error, true);
  }
}

static pipeline_cfg_t make_tcp_test_pipe_cfg(tcp_pipe_tracker_t *tr) {
  pipeline_cfg_t cfg = {
      .i2s_cfg =
          {
              .port = TEST_TCP_I2S_PORT,
              .role = I2S_ROLE_MASTER,
              .is_tx = true,
              .audio_cfg =
                  {.rate = 44100, .bits = 16, .mode = 2, .frame_size = 4},
              .gpio_cfg = {.mclk_gpio = TEST_TCP_I2S_MCLK,
                           .bclk_gpio = TEST_TCP_I2S_BCLK,
                           .ws_gpio = TEST_TCP_I2S_WS,
                           .dout_gpio = TEST_TCP_I2S_DOUT,
                           .din_gpio = TEST_TCP_I2S_DIN},
              .dma_cfg = {.dma_buf_count = 4,
                          .dma_buf_len = 256,
                          .auto_clear = true},
          },
      .cmp_buf_bytes = 64U * 1024U,
      .pcm_buf_bytes = 128U * 1024U,
      .prebuffer_bytes = 2U * 1024U,
      .event_cb = tcp_pipe_evt_cb,
      .event_user_ctx = tr,
  };
  return cfg;
}

static void cleanup_tcp_test(pipeline_t p, asrc_tcp_t src, uint8_t *buf) {
  if (p) {
    if (pipeline_get_state(p) != PIPE_STATE_STOPPED) {
      pipeline_stop(p);
    }
    pipeline_destroy(p);
  }
  if (src) {
    asrc_tcp_destroy(src);
  }
  if (buf) {
    heap_caps_free(buf);
  }
  vTaskDelay(pdMS_TO_TICKS(25));
}

/* ====================================================================
 * 1. WALIDACJA ARGUMENTÓW, RECONFIG I TIMEOUT POŁĄCZENIA
 * ==================================================================== */
TEST_CASE("asrc_tcp: walidacja argumentow, reconfig i timeout accept()",
          "[asrc_tcp]") {
  ensure_lwip_initialized();

  asrc_tcp_handle_storage_t storage;
  asrc_tcp_t src = NULL;

  TEST_ASSERT_EQUAL(ASRC_TCP_ERR_INVALID_ARG, asrc_tcp_init(NULL, NULL, &src));
  TEST_ASSERT_EQUAL(ASRC_TCP_ERR_INVALID_ARG,
                    asrc_tcp_init(&storage, NULL, &src));

  asrc_tcp_cfg_t bad_port = {
      .mode = ASRC_TCP_MODE_SERVER,
      .port = 0,
  };
  TEST_ASSERT_EQUAL(ASRC_TCP_ERR_INVALID_ARG,
                    asrc_tcp_init(&storage, &bad_port, &src));

  asrc_tcp_cfg_t bad_client = {
      .mode = ASRC_TCP_MODE_CLIENT,
      .port = 8000,
  };
  TEST_ASSERT_EQUAL(ASRC_TCP_ERR_INVALID_ARG,
                    asrc_tcp_init(&storage, &bad_client, &src));

  asrc_tcp_cfg_t cfg = {
      .mode = ASRC_TCP_MODE_SERVER,
      .port = 18080,
      .connect_timeout_ms = 80,
      .recv_timeout_ms = 50,
  };
  TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_init(&storage, &cfg, &src));
  TEST_ASSERT_NOT_NULL(src);

  cfg.port = 18081;
  TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_reconfig(src, &cfg));

  const pipeline_src_ops_t *ops = asrc_tcp_get_ops();
  TEST_ASSERT_NOT_NULL(ops);
  TEST_ASSERT_FALSE(ops->open(src));

  asrc_tcp_diag_t diag = asrc_tcp_get_diag(src);
  TEST_ASSERT_FALSE(diag.is_open);
  TEST_ASSERT_FALSE(diag.is_connected);
  TEST_ASSERT_EQUAL_UINT32(1, diag.err_cnt);

  TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_reset_diag(src));
  diag = asrc_tcp_get_diag(src);
  TEST_ASSERT_EQUAL_UINT32(0, diag.err_cnt);

  TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_destroy(src));
}

/* ====================================================================
 * 2. STRUMIEŃ WAV PRZEZ LOOPBACK TCP (127.0.0.1) DO PIPE_EVT_EOS
 * ==================================================================== */
TEST_CASE("asrc_tcp: strumien WAV przez loopback TCP (127.0.0.1) do EOS",
          "[asrc_tcp]") {
  ensure_lwip_initialized();

  const size_t cap = 16U * 1024U;
  uint8_t *wav_buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  TEST_ASSERT_NOT_NULL(wav_buf);

  size_t wav_len = build_test_wav(wav_buf, cap, 48000, 2, 16, 2048);
  TEST_ASSERT_GREATER_THAN(44, wav_len);

  asrc_tcp_handle_storage_t storage;
  asrc_tcp_t src = NULL;
  asrc_tcp_cfg_t tcfg = {
      .mode = ASRC_TCP_MODE_SERVER,
      .port = 18082,
      .connect_timeout_ms = 2000,
      .recv_timeout_ms = 100,
  };
  TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_init(&storage, &tcfg, &src));

  tcp_pipe_tracker_t tr = {0};
  pipeline_cfg_t pcfg = make_tcp_test_pipe_cfg(&tr);
  pipeline_t p = NULL;
  if (pipeline_create(&pcfg, &p) != PIPE_OK) {
    cleanup_tcp_test(NULL, src, wav_buf);
    TEST_FAIL_MESSAGE("pipeline_create failed");
  }
  if (pipeline_start(p) != PIPE_OK) {
    cleanup_tcp_test(p, src, wav_buf);
    TEST_FAIL_MESSAGE("pipeline_start failed");
  }

  tcp_client_sender_ctx_t sender = {
      .port = 18082,
      .payload = wav_buf,
      .payload_len = wav_len,
      .chunk_size = 333,
      .chunk_delay_ms = 10,
  };
  BaseType_t t_ok = xTaskCreatePinnedToCore(tcp_loopback_sender_task, "tcp_snd",
                                            4096, &sender, 4, NULL, 0);
  if (t_ok != pdPASS) {
    cleanup_tcp_test(p, src, wav_buf);
    TEST_FAIL_MESSAGE("xTaskCreate tcp_snd failed");
  }

  pipeline_src_cfg_t scfg = {0};
  asrc_tcp_fill_compressed_cfg(src, "tcp_wav_48k", ADEC_CODEC_WAV, &scfg);

  if (pipeline_cmd_play(p, &scfg) != PIPE_OK) {
    cleanup_tcp_test(p, src, wav_buf);
    TEST_FAIL_MESSAGE("pipeline_cmd_play failed");
  }

  TickType_t start = xTaskGetTickCount();
  while (!atomic_load(&tr.got_eos) &&
         (xTaskGetTickCount() - start) < pdMS_TO_TICKS(3000)) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  /* Pobieramy stan przed sprzątaniem (odporność na longjmp Unity) */
  bool got_eos = atomic_load(&tr.got_eos);
  bool got_err = atomic_load(&tr.got_error);
  bool snd_done = atomic_load(&sender.done);
  bool snd_ok = atomic_load(&sender.success);
  adec_info_t info = tr.last_info;
  asrc_tcp_diag_t tdiag = asrc_tcp_get_diag(src);

  cleanup_tcp_test(p, src, wav_buf);

  TEST_ASSERT_TRUE_MESSAGE(got_eos,
                           "Strumien TCP WAV nie dotarl do PIPE_EVT_EOS!");
  TEST_ASSERT_FALSE(got_err);
  TEST_ASSERT_TRUE(snd_done);
  TEST_ASSERT_TRUE(snd_ok);
  TEST_ASSERT_EQUAL_UINT32(48000, info.sample_rate);
  TEST_ASSERT_EQUAL_UINT8(2, info.channels);
  TEST_ASSERT_EQUAL_UINT8(16, info.bits);
  TEST_ASSERT_EQUAL_UINT64(wav_len, tdiag.rx_bytes);
  TEST_ASSERT_FALSE(tdiag.is_open);
}

/* ====================================================================
 * 3. SUROWY PCM PRZEZ TCP Z WYRÓWNANIEM RAMEK (frame_align_bytes = 8)
 * ==================================================================== */
TEST_CASE("asrc_tcp: raw PCM przez loopback TCP z wyrownaniem ramek 8 B",
          "[asrc_tcp]") {
  ensure_lwip_initialized();

  const size_t raw_bytes = 1024U * 8U;
  uint8_t *raw_buf =
      heap_caps_malloc(raw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  TEST_ASSERT_NOT_NULL(raw_buf);
  memset(raw_buf, 0x11, raw_bytes);

  asrc_tcp_handle_storage_t storage;
  asrc_tcp_t src = NULL;
  asrc_tcp_cfg_t tcfg = {
      .mode = ASRC_TCP_MODE_SERVER,
      .port = 18083,
      .connect_timeout_ms = 2000,
      .recv_timeout_ms = 100,
      .frame_align_bytes = 8,
  };
  TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_init(&storage, &tcfg, &src));

  tcp_pipe_tracker_t tr = {0};
  pipeline_cfg_t pcfg = make_tcp_test_pipe_cfg(&tr);
  pipeline_t p = NULL;
  if (pipeline_create(&pcfg, &p) != PIPE_OK) {
    cleanup_tcp_test(NULL, src, raw_buf);
    TEST_FAIL_MESSAGE("pipeline_create failed");
  }
  if (pipeline_start(p) != PIPE_OK) {
    cleanup_tcp_test(p, src, raw_buf);
    TEST_FAIL_MESSAGE("pipeline_start failed");
  }

  tcp_client_sender_ctx_t sender = {
      .port = 18083,
      .payload = raw_buf,
      .payload_len = raw_bytes,
      .chunk_size = 259,
      .chunk_delay_ms = 10,
  };
  BaseType_t t_ok = xTaskCreatePinnedToCore(
      tcp_loopback_sender_task, "tcp_raw_snd", 4096, &sender, 4, NULL, 0);
  if (t_ok != pdPASS) {
    cleanup_tcp_test(p, src, raw_buf);
    TEST_FAIL_MESSAGE("xTaskCreate tcp_raw_snd failed");
  }

  ai2s_audio_cfg_t pcm_cfg = {
      .rate = 48000,
      .bits = 24,
      .mode = 2,
      .frame_size = 8,
  };
  pipeline_src_cfg_t scfg = {0};
  asrc_tcp_fill_raw_pcm_cfg(src, "tcp_raw_24b", &pcm_cfg, &scfg);

  if (pipeline_cmd_play(p, &scfg) != PIPE_OK) {
    cleanup_tcp_test(p, src, raw_buf);
    TEST_FAIL_MESSAGE("pipeline_cmd_play failed");
  }

  TickType_t start = xTaskGetTickCount();
  while (!atomic_load(&tr.got_eos) &&
         (xTaskGetTickCount() - start) < pdMS_TO_TICKS(3000)) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  bool got_eos = atomic_load(&tr.got_eos);
  bool got_err = atomic_load(&tr.got_error);
  pipeline_diag_t pdiag = {0};
  pipeline_get_diag(p, &pdiag);

  cleanup_tcp_test(p, src, raw_buf);

  TEST_ASSERT_TRUE_MESSAGE(got_eos,
                           "Strumien TCP raw PCM nie dotarl do PIPE_EVT_EOS!");
  TEST_ASSERT_FALSE(got_err);
  TEST_ASSERT_EQUAL_UINT32(raw_bytes, pdiag.i2s_diag.wr_bytes);
  TEST_ASSERT_EQUAL_UINT32(1024, pdiag.i2s_diag.wr_frames);
}
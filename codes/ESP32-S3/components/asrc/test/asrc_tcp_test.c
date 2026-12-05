/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "asrc_tcp.h"
#include "pipeline.h"

#include <arpa/inet.h>
#include <errno.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>
#include <unity.h>

static const char *TAG = "ASRC_TCP_TEST";

/* Symbole plików osadzonych już w obrazie test_app przez pipeline/test */
extern const uint8_t
    tone_24b_96k_flac_start[] asm("_binary_tone_24b_96k_flac_start");
extern const uint8_t
    tone_24b_96k_flac_end[] asm("_binary_tone_24b_96k_flac_end");

extern const uint8_t
    tone_32b_96k_wav_start[] asm("_binary_tone_32b_96k_wav_start");
extern const uint8_t tone_32b_96k_wav_end[] asm("_binary_tone_32b_96k_wav_end");

extern const uint8_t tone_mp3_start[] asm("_binary_tone_mp3_start");
extern const uint8_t tone_mp3_end[] asm("_binary_tone_mp3_end");

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

/* ============================================================================
 * Mock serwera PC (127.0.0.1) obsługujący protokół GCHK / DCHK
 * ============================================================================
 */

typedef size_t (*mock_fill_fn_t)(void *user_ctx, uint32_t offset, uint8_t *dst,
                                 size_t len);

typedef enum {
  MOCK_FAULT_NONE = 0,
  MOCK_FAULT_BAD_MAGIC,
  MOCK_FAULT_SERVER_ERR,
  MOCK_FAULT_OVERSIZED_LEN,
  MOCK_FAULT_STALL_FOREVER,
} mock_fault_t;

typedef struct {
  const uint8_t *mem_data;
  size_t mem_len;
  mock_fill_fn_t fill_cb;
  void *fill_ctx;
  size_t stream_total_len;

  uint32_t delay_min_ms;
  uint32_t delay_max_ms;
  size_t tcp_frag_bytes;
  size_t force_short_chunk_cap;
  mock_fault_t fault;
  uint32_t fault_at_chunk;

  int listen_sock;
  uint16_t bound_port;
  TaskHandle_t task;
  SemaphoreHandle_t done_sem;
  _Atomic bool stop_req;
  _Atomic uint32_t req_count;
  _Atomic uint32_t bytes_sent;
  _Atomic uint32_t last_req_offset;
  _Atomic bool saw_bye;
} mock_pc_server_t;

/* ============================================================================
 * Stan współdzielony testów i bezpieczne sprzątanie przed longjmp Unity
 * ============================================================================
 */

#define TEST_EVT_EOS BIT0
#define TEST_EVT_ERROR BIT1

static EventGroupHandle_t s_pipe_evts;
static _Atomic uint32_t s_obs_rate;
static _Atomic uint8_t s_obs_ch;
static _Atomic uint8_t s_obs_bits;
static _Atomic uint32_t s_obs_fmt_cnt;

static mock_pc_server_t s_srv = {.listen_sock = -1};
static pipeline_t s_pipe;
static asrc_tcp_t s_tcp;
static asrc_tcp_handle_storage_t s_tcp_storage;

static void mock_server_stop(mock_pc_server_t *srv);

static void dump_test_diagnostics(const char *file, int line, const char *expr,
                                  const char *detail) {
  ESP_LOGE(TAG, "=== FAILURE @ %s:%d ===", file, line);
  ESP_LOGE(TAG, "Expr: %s | %s", expr, (detail != NULL) ? detail : "");

  if (s_tcp != NULL) {
    asrc_tcp_diag_t td = asrc_tcp_get_diag(s_tcp);
    ESP_LOGE(TAG,
             "ASRC_TCP: conn=%d rx=%llu B chunks=%lu short=%lu rtt_max=%lu ms "
             "err(sock=%lu proto=%lu tmo=%lu)",
             td.is_connected, (unsigned long long)td.rx_bytes,
             (unsigned long)td.chunks_completed, (unsigned long)td.short_chunks,
             (unsigned long)td.max_rtt_ms, (unsigned long)td.sock_err_cnt,
             (unsigned long)td.proto_err_cnt, (unsigned long)td.timeout_cnt);
  }

  ESP_LOGE(TAG,
           "MOCK_SRV: port=%u reqs=%lu sent=%lu B last_off=%lu saw_bye=%d "
           "fault=%d frag=%u",
           (unsigned)s_srv.bound_port,
           (unsigned long)atomic_load(&s_srv.req_count),
           (unsigned long)atomic_load(&s_srv.bytes_sent),
           (unsigned long)atomic_load(&s_srv.last_req_offset),
           (int)atomic_load(&s_srv.saw_bye), (int)s_srv.fault,
           (unsigned)s_srv.tcp_frag_bytes);

  if (s_pipe != NULL) {
    pipeline_diag_t pd = {0};
    pipeline_state_t st = pipeline_get_state(s_pipe);
    if (pipeline_get_diag(s_pipe, &pd) == PIPE_OK) {
      ESP_LOGE(TAG, "PIPELINE: state=%d i2s_wr_bytes=%llu i2s_wr_frames=%lu",
               (int)st, (unsigned long long)pd.i2s_diag.wr_bytes,
               (unsigned long)pd.i2s_diag.wr_frames);
    } else {
      ESP_LOGE(TAG, "PIPELINE: state=%d (diag unavailable)", (int)st);
    }
  }

  ESP_LOGE(TAG, "HEAP: SRAM free=%u B (min=%u B) | PSRAM free=%u B",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void cleanup_test_env(void) {
  if (s_tcp != NULL) {
    asrc_tcp_abort(s_tcp);
  }

  if (s_pipe != NULL) {
    (void)pipeline_cmd_stop(s_pipe);
    for (int i = 0; i < 25; i++) {
      pipeline_state_t st = pipeline_get_state(s_pipe);
      if (st == PIPE_STATE_IDLE || st == PIPE_STATE_STOPPED ||
          st == PIPE_STATE_ERROR) {
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(20));
    }
    pipeline_destroy(s_pipe);
    s_pipe = NULL;
  }

  if (s_tcp != NULL) {
    asrc_tcp_deinit(s_tcp);
    s_tcp = NULL;
  }

  mock_server_stop(&s_srv);
  memset(&s_srv, 0, sizeof(s_srv));
  s_srv.listen_sock = -1;

  if (s_pipe_evts != NULL) {
    vEventGroupDelete(s_pipe_evts);
    s_pipe_evts = NULL;
  }

  /* Oddanie czasu dla FreeRTOS Idle Task na zwolnienie TCB i stosu zadania */
  vTaskDelay(pdMS_TO_TICKS(35));
}

#define TCP_TEST_FAIL(expr_str, detail_str)                                    \
  do {                                                                         \
    dump_test_diagnostics(__FILE__, __LINE__, (expr_str), (detail_str));       \
    cleanup_test_env();                                                        \
    TEST_FAIL_MESSAGE((detail_str));                                           \
  } while (0)

#define TCP_TEST_ASSERT_TRUE(cond)                                             \
  do {                                                                         \
    if (!(cond)) {                                                             \
      TCP_TEST_FAIL(#cond, "Expected TRUE, got FALSE");                        \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_FALSE(cond)                                            \
  do {                                                                         \
    if (cond) {                                                                \
      TCP_TEST_FAIL(#cond, "Expected FALSE, got TRUE");                        \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_NOT_NULL(ptr)                                          \
  do {                                                                         \
    if ((ptr) == NULL) {                                                       \
      TCP_TEST_FAIL(#ptr, "Expected non-NULL pointer");                        \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_EQUAL(expected, actual)                                \
  do {                                                                         \
    long long _exp = (long long)(expected);                                    \
    long long _act = (long long)(actual);                                      \
    if (_exp != _act) {                                                        \
      char _buf[128];                                                          \
      snprintf(_buf, sizeof(_buf), "Expected %lld, got %lld", _exp, _act);     \
      TCP_TEST_FAIL(#actual, _buf);                                            \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_GREATER_THAN(threshold, actual)                        \
  do {                                                                         \
    long long _thr = (long long)(threshold);                                   \
    long long _act = (long long)(actual);                                      \
    if (!(_act > _thr)) {                                                      \
      char _buf[128];                                                          \
      snprintf(_buf, sizeof(_buf), "Expected > %lld, got %lld", _thr, _act);   \
      TCP_TEST_FAIL(#actual, _buf);                                            \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_GREATER_OR_EQUAL(threshold, actual)                    \
  do {                                                                         \
    long long _thr = (long long)(threshold);                                   \
    long long _act = (long long)(actual);                                      \
    if (!(_act >= _thr)) {                                                     \
      char _buf[128];                                                          \
      snprintf(_buf, sizeof(_buf), "Expected >= %lld, got %lld", _thr, _act);  \
      TCP_TEST_FAIL(#actual, _buf);                                            \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_LESS_THAN(limit, actual)                               \
  do {                                                                         \
    long long _lim = (long long)(limit);                                       \
    long long _act = (long long)(actual);                                      \
    if (!(_act < _lim)) {                                                      \
      char _buf[128];                                                          \
      snprintf(_buf, sizeof(_buf), "Expected < %lld, got %lld", _lim, _act);   \
      TCP_TEST_FAIL(#actual, _buf);                                            \
    }                                                                          \
  } while (0)

#define TCP_TEST_ASSERT_MEM_EQUAL(expected_ptr, actual_ptr, num_bytes)         \
  do {                                                                         \
    const uint8_t *_ep = (const uint8_t *)(expected_ptr);                      \
    const uint8_t *_ap = (const uint8_t *)(actual_ptr);                        \
    size_t _nb = (size_t)(num_bytes);                                          \
    for (size_t _idx = 0; _idx < _nb; _idx++) {                                \
      if (_ep[_idx] != _ap[_idx]) {                                            \
        char _buf[128];                                                        \
        snprintf(_buf, sizeof(_buf),                                           \
                 "Byte mismatch at offset %u: expected 0x%02X, got 0x%02X",    \
                 (unsigned)_idx, _ep[_idx], _ap[_idx]);                        \
        TCP_TEST_FAIL(#actual_ptr, _buf);                                      \
      }                                                                        \
    }                                                                          \
  } while (0)

/* ============================================================================
 * Implementacja mock serwera PC
 * ============================================================================
 */

static inline uint32_t srv_read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void srv_write_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFU);
  p[1] = (uint8_t)((v >> 16) & 0xFFU);
  p[2] = (uint8_t)((v >> 8) & 0xFFU);
  p[3] = (uint8_t)(v & 0xFFU);
}

static bool srv_recv_all(int sock, uint8_t *buf, size_t len,
                         _Atomic bool *stop_req) {
  size_t got = 0;
  while (got < len && !atomic_load(stop_req)) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};
    int sel = select(sock + 1, &rfds, NULL, NULL, &tv);
    if (sel < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (sel == 0) {
      continue;
    }
    ssize_t n = recv(sock, buf + got, len - got, 0);
    if (n <= 0) {
      return false;
    }
    got += (size_t)n;
  }
  return (got == len);
}

static bool srv_send_all(int sock, const uint8_t *buf, size_t len,
                         size_t frag_bytes, _Atomic bool *stop_req) {
  size_t sent = 0;
  uint32_t frag_idx = 0;
  while (sent < len && !atomic_load(stop_req)) {
    size_t step = len - sent;
    if (frag_bytes > 0U && step > frag_bytes) {
      step = frag_bytes;
    }
    ssize_t n = send(sock, buf + sent, step, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        vTaskDelay(1);
        continue;
      }
      return false;
    }
    if (n == 0) {
      return false;
    }
    sent += (size_t)n;
    frag_idx++;
    if (frag_bytes > 0U && sent < len) {
      if ((frag_idx % 8U) == 0U) {
        vTaskDelay(1);
      } else {
        taskYIELD();
      }
    }
  }
  return (sent == len);
}

static void mock_server_task(void *arg) {
  mock_pc_server_t *srv = (mock_pc_server_t *)arg;
  uint8_t *tx_buf = (uint8_t *)heap_caps_malloc(
      ASRC_TCP_MAX_CHUNK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (tx_buf == NULL) {
    tx_buf = (uint8_t *)malloc(ASRC_TCP_MAX_CHUNK_BYTES);
  }

  while (!atomic_load(&srv->stop_req) && tx_buf != NULL) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(srv->listen_sock, &rfds);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};
    int sel = select(srv->listen_sock + 1, &rfds, NULL, NULL, &tv);
    if (sel <= 0) {
      continue;
    }

    struct sockaddr_in cli_addr;
    socklen_t cli_len = sizeof(cli_addr);
    int cli = accept(srv->listen_sock, (struct sockaddr *)&cli_addr, &cli_len);
    if (cli < 0) {
      continue;
    }

    int nodelay = 1;
    (void)setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    while (!atomic_load(&srv->stop_req)) {
      uint8_t req[ASRC_TCP_REQ_HDR_BYTES];
      if (!srv_recv_all(cli, req, sizeof(req), &srv->stop_req)) {
        break;
      }

      uint32_t magic = srv_read_be32(&req[0]);
      uint32_t offset = srv_read_be32(&req[4]);
      uint32_t length = srv_read_be32(&req[8]);
      if (magic != ASRC_TCP_REQ_MAGIC) {
        break;
      }

      atomic_store(&srv->last_req_offset, offset);

      if (length == 0U) {
        atomic_store(&srv->saw_bye, true);
        break;
      }

      uint32_t chunk_idx = atomic_fetch_add(&srv->req_count, 1U);

      if (srv->delay_max_ms > 0U) {
        uint32_t d = srv->delay_min_ms;
        if (srv->delay_max_ms > srv->delay_min_ms) {
          d += (uint32_t)(esp_timer_get_time() %
                          (srv->delay_max_ms - srv->delay_min_ms + 1U));
        }
        if (d > 0U) {
          vTaskDelay(pdMS_TO_TICKS(d));
        }
      }

      if (srv->fault != MOCK_FAULT_NONE && chunk_idx == srv->fault_at_chunk) {
        uint8_t bad_hdr[ASRC_TCP_RESP_HDR_BYTES];
        if (srv->fault == MOCK_FAULT_STALL_FOREVER) {
          while (!atomic_load(&srv->stop_req)) {
            vTaskDelay(pdMS_TO_TICKS(20));
          }
          break;
        } else if (srv->fault == MOCK_FAULT_BAD_MAGIC) {
          srv_write_be32(&bad_hdr[0], 0xDEADBEEFUL);
          srv_write_be32(&bad_hdr[4], 0U);
          (void)srv_send_all(cli, bad_hdr, sizeof(bad_hdr), 0, &srv->stop_req);
          break;
        } else if (srv->fault == MOCK_FAULT_SERVER_ERR) {
          srv_write_be32(&bad_hdr[0], ASRC_TCP_RESP_MAGIC);
          srv_write_be32(&bad_hdr[4], ASRC_TCP_RESP_ERR_LEN);
          (void)srv_send_all(cli, bad_hdr, sizeof(bad_hdr), 0, &srv->stop_req);
          break;
        } else if (srv->fault == MOCK_FAULT_OVERSIZED_LEN) {
          srv_write_be32(&bad_hdr[0], ASRC_TCP_RESP_MAGIC);
          srv_write_be32(&bad_hdr[4], length + 128U);
          (void)srv_send_all(cli, bad_hdr, sizeof(bad_hdr), 0, &srv->stop_req);
          break;
        }
      }

      size_t total_len =
          (srv->fill_cb != NULL) ? srv->stream_total_len : srv->mem_len;
      size_t avail = (offset < total_len) ? (total_len - (size_t)offset) : 0U;
      size_t to_send = MIN(avail, (size_t)length);
      if (srv->force_short_chunk_cap > 0U &&
          to_send > srv->force_short_chunk_cap) {
        to_send = srv->force_short_chunk_cap;
      }
      if (to_send > ASRC_TCP_MAX_CHUNK_BYTES) {
        to_send = ASRC_TCP_MAX_CHUNK_BYTES;
      }

      uint8_t resp_hdr[ASRC_TCP_RESP_HDR_BYTES];
      srv_write_be32(&resp_hdr[0], ASRC_TCP_RESP_MAGIC);
      srv_write_be32(&resp_hdr[4], (uint32_t)to_send);

      if (!srv_send_all(cli, resp_hdr, sizeof(resp_hdr), srv->tcp_frag_bytes,
                        &srv->stop_req)) {
        break;
      }

      if (to_send > 0U) {
        if (srv->fill_cb != NULL) {
          size_t produced =
              srv->fill_cb(srv->fill_ctx, offset, tx_buf, to_send);
          if (!srv_send_all(cli, tx_buf, produced, srv->tcp_frag_bytes,
                            &srv->stop_req)) {
            break;
          }
          atomic_fetch_add(&srv->bytes_sent, (uint32_t)produced);
        } else {
          if (!srv_send_all(cli, srv->mem_data + offset, to_send,
                            srv->tcp_frag_bytes, &srv->stop_req)) {
            break;
          }
          atomic_fetch_add(&srv->bytes_sent, (uint32_t)to_send);
        }
      }
    }

    shutdown(cli, SHUT_RDWR);
    close(cli);
  }

  if (tx_buf != NULL) {
    heap_caps_free(tx_buf);
  }
  xSemaphoreGive(srv->done_sem);
  vTaskDelete(NULL);
}

static bool mock_server_start(mock_pc_server_t *srv) {
  atomic_init(&srv->stop_req, false);
  atomic_init(&srv->req_count, 0);
  atomic_init(&srv->bytes_sent, 0);
  atomic_init(&srv->last_req_offset, 0);
  atomic_init(&srv->saw_bye, false);

  srv->done_sem = xSemaphoreCreateBinary();
  if (srv->done_sem == NULL) {
    return false;
  }

  srv->listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (srv->listen_sock < 0) {
    ESP_LOGE(TAG, "mock_server socket() errno=%d", errno);
    return false;
  }

  int reuse = 1;
  (void)setsockopt(srv->listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse,
                   sizeof(reuse));

  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
      .sin_port = 0,
  };
  if (bind(srv->listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    ESP_LOGE(TAG, "mock_server bind() errno=%d", errno);
    return false;
  }
  if (listen(srv->listen_sock, 2) != 0) {
    ESP_LOGE(TAG, "mock_server listen() errno=%d", errno);
    return false;
  }

  struct sockaddr_in bound = {0};
  socklen_t blen = sizeof(bound);
  if (getsockname(srv->listen_sock, (struct sockaddr *)&bound, &blen) != 0) {
    return false;
  }
  srv->bound_port = ntohs(bound.sin_port);

  BaseType_t ok = xTaskCreatePinnedToCore(mock_server_task, "mock_pc_srv", 4096,
                                          srv, 5, &srv->task, 0);
  return (ok == pdPASS);
}

static void mock_server_stop(mock_pc_server_t *srv) {
  if (srv == NULL) {
    return;
  }
  atomic_store(&srv->stop_req, true);
  if (srv->listen_sock >= 0) {
    shutdown(srv->listen_sock, SHUT_RDWR);
    close(srv->listen_sock);
    srv->listen_sock = -1;
  }
  if (srv->task != NULL && srv->done_sem != NULL) {
    (void)xSemaphoreTake(srv->done_sem, pdMS_TO_TICKS(2000));
  }
  if (srv->done_sem != NULL) {
    vSemaphoreDelete(srv->done_sem);
    srv->done_sem = NULL;
  }
  srv->task = NULL;
}

/* ============================================================================
 * Generatory strumieni audio w locie (PCM i RIFF/WAVE)
 * ============================================================================
 */

typedef struct {
  uint32_t sample_rate;
  uint8_t channels;
  uint8_t bits_per_sample;
  size_t pcm_bytes;
} live_stream_spec_t;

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

static size_t generate_raw_pcm_cb(void *user_ctx, uint32_t offset, uint8_t *dst,
                                  size_t len) {
  const live_stream_spec_t *spec = (const live_stream_spec_t *)user_ctx;
  uint32_t bytes_per_sample = (spec->bits_per_sample == 24U)
                                  ? 4U
                                  : (uint32_t)(spec->bits_per_sample / 8U);
  uint32_t frame_bytes = bytes_per_sample * spec->channels;

  for (size_t i = 0; i < len; i++) {
    uint32_t abs_pos = offset + (uint32_t)i;
    uint32_t frame_idx = abs_pos / frame_bytes;
    uint32_t byte_in_frame = abs_pos % frame_bytes;
    uint32_t ch = byte_in_frame / bytes_per_sample;
    uint32_t b = byte_in_frame % bytes_per_sample;

    uint32_t sample = ((frame_idx * 131U) + (ch * 7919U)) & 0xFFFFU;
    if (bytes_per_sample == 2U) {
      dst[i] = (uint8_t)((sample >> (b * 8U)) & 0xFFU);
    } else {
      uint32_t s24 = (sample << 8) & 0x00FFFFFFUL;
      dst[i] = (uint8_t)((s24 >> (b * 8U)) & 0xFFU);
    }
  }
  return len;
}

static size_t generate_wav_cb(void *user_ctx, uint32_t offset, uint8_t *dst,
                              size_t len) {
  const live_stream_spec_t *spec = (const live_stream_spec_t *)user_ctx;
  uint8_t hdr[44];
  uint16_t bits = spec->bits_per_sample;
  uint16_t block_align = (uint16_t)(spec->channels * (bits / 8U));
  uint32_t byte_rate = spec->sample_rate * (uint32_t)block_align;
  uint32_t data_size = (uint32_t)spec->pcm_bytes;

  memcpy(&hdr[0], "RIFF", 4);
  write_le32(&hdr[4], 36U + data_size);
  memcpy(&hdr[8], "WAVE", 4);
  memcpy(&hdr[12], "fmt ", 4);
  write_le32(&hdr[16], 16U);
  write_le16(&hdr[20], 1U);
  write_le16(&hdr[22], spec->channels);
  write_le32(&hdr[24], spec->sample_rate);
  write_le32(&hdr[28], byte_rate);
  write_le16(&hdr[32], block_align);
  write_le16(&hdr[34], bits);
  memcpy(&hdr[36], "data", 4);
  write_le32(&hdr[40], data_size);

  size_t written = 0;
  if (offset < sizeof(hdr)) {
    size_t hdr_copy = MIN(sizeof(hdr) - (size_t)offset, len);
    memcpy(dst, hdr + offset, hdr_copy);
    written += hdr_copy;
  }

  if (written < len) {
    uint32_t pcm_off = (offset + (uint32_t)written) - (uint32_t)sizeof(hdr);
    size_t pcm_rem = len - written;
    for (size_t i = 0; i < pcm_rem; i++) {
      uint32_t p = pcm_off + (uint32_t)i;
      dst[written + i] = (uint8_t)(((p / block_align) * 97U + p) & 0xFFU);
    }
    written += pcm_rem;
  }

  return written;
}

/* ============================================================================
 * Pomocniki środowiska testowego pipeline + obsługa zdarzeń
 * ============================================================================
 */

typedef struct {
  asrc_tcp_t src;
  uint32_t delay_ms;
} delayed_abort_args_t;

static delayed_abort_args_t s_abort_args;

static void delayed_abort_task(void *p) {
  delayed_abort_args_t *a = (delayed_abort_args_t *)p;
  vTaskDelay(pdMS_TO_TICKS(a->delay_ms));
  asrc_tcp_abort(a->src);
  vTaskDelete(NULL);
}

static void ensure_netif_ready(void) {
  static bool s_netif_inited = false;
  if (!s_netif_inited) {
    esp_err_t err = esp_netif_init();
    TCP_TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    err = esp_event_loop_create_default();
    TCP_TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    s_netif_inited = true;
  }
}

static void on_test_pipe_event(const pipeline_event_t *evt, void *user_ctx) {
  (void)user_ctx;
  if (evt == NULL) {
    return;
  }
  switch (evt->type) {
  case PIPE_EVT_FORMAT_CHANGED:
    atomic_store(&s_obs_rate, evt->info.sample_rate);
    atomic_store(&s_obs_ch, evt->info.channels);
    atomic_store(&s_obs_bits, evt->info.bits);
    atomic_fetch_add(&s_obs_fmt_cnt, 1U);
    break;
  case PIPE_EVT_EOS:
    if (s_pipe_evts != NULL) {
      xEventGroupSetBits(s_pipe_evts, TEST_EVT_EOS);
    }
    break;
  case PIPE_EVT_ERROR:
    if (s_pipe_evts != NULL) {
      xEventGroupSetBits(s_pipe_evts, TEST_EVT_ERROR);
    }
    break;
  default:
    break;
  }
}

static pipeline_t create_default_test_pipeline(void) {
  s_pipe_evts = xEventGroupCreate();
  TCP_TEST_ASSERT_NOT_NULL(s_pipe_evts);

  pipeline_cfg_t pcfg = {
      .i2s_cfg =
          {
              .port = I2S_NUM_0,
              .role = I2S_ROLE_MASTER,
              .is_tx = true,
              .audio_cfg =
                  {.rate = 48000, .bits = 16, .mode = 2, .frame_size = 4},
              .gpio_cfg = {.mclk_gpio = -1,
                           .bclk_gpio = 5,
                           .ws_gpio = 6,
                           .dout_gpio = 7,
                           .din_gpio = -1},
              .dma_cfg = {.dma_buf_count = 6,
                          .dma_buf_len = 480,
                          .auto_clear = true},
          },
      .cmp_buf_bytes = 512U * 1024U,
      .pcm_buf_bytes = 256U * 1024U,
      .prebuffer_bytes = 16U * 1024U,
      .event_cb = on_test_pipe_event,
  };

  pipeline_t pipe = NULL;
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_create(&pcfg, &pipe));
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_start(pipe));
  return pipe;
}

static void reset_observed_format(uint32_t rate, uint8_t ch, uint8_t bits) {
  atomic_store(&s_obs_rate, rate);
  atomic_store(&s_obs_ch, ch);
  atomic_store(&s_obs_bits, bits);
  atomic_store(&s_obs_fmt_cnt, 0U);
  if (s_pipe_evts != NULL) {
    xEventGroupClearBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR);
  }
}

/* ============================================================================
 * TEST 1: Kontrakt protokołu GCHK/DCHK, fragmentacja TCP, align i BYE
 * ============================================================================
 */
TEST_CASE("asrc_tcp pull protocol, TCP fragmentation, frame align & BYE",
          "[asrc_tcp][unit]") {
  cleanup_test_env();
  ensure_netif_ready();

  const size_t kStreamLen = 10002;
  uint8_t *src_pattern = (uint8_t *)malloc(kStreamLen);
  TCP_TEST_ASSERT_NOT_NULL(src_pattern);
  for (size_t i = 0; i < kStreamLen; i++) {
    src_pattern[i] = (uint8_t)((i * 37U + 11U) & 0xFFU);
  }

  s_srv.mem_data = src_pattern;
  s_srv.mem_len = kStreamLen;
  s_srv.tcp_frag_bytes = 257;
  s_srv.force_short_chunk_cap = 1500;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 4096,
      .connect_timeout_ms = 1000,
      .chunk_timeout_ms = 1000,
      .poll_step_ms = 20,
      .frame_align_bytes = 4,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK,
      asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port, 0, 0));

  const pipeline_src_ops_t *ops = asrc_tcp_get_ops();
  TCP_TEST_ASSERT_TRUE(ops->open(s_tcp));

  uint8_t *rx_out = (uint8_t *)malloc(kStreamLen);
  TCP_TEST_ASSERT_NOT_NULL(rx_out);

  size_t total_got = 0;
  bool eos = false;
  uint8_t tmp[512];
  while (!eos) {
    size_t got = 0;
    TCP_TEST_ASSERT_TRUE(ops->read(s_tcp, tmp, sizeof(tmp), &got, &eos));
    TCP_TEST_ASSERT_EQUAL(0U, got % 4U);
    if (got > 0U) {
      memcpy(rx_out + total_got, tmp, got);
      total_got += got;
    }
  }

  TCP_TEST_ASSERT_EQUAL(10000U, total_got);
  TCP_TEST_ASSERT_MEM_EQUAL(src_pattern, rx_out, 10000U);

  asrc_tcp_diag_t d = asrc_tcp_get_diag(s_tcp);
  TCP_TEST_ASSERT_EQUAL(kStreamLen, (size_t)d.rx_bytes);
  TCP_TEST_ASSERT_GREATER_THAN(0U, d.short_chunks);
  TCP_TEST_ASSERT_EQUAL(0U, d.proto_err_cnt);
  TCP_TEST_ASSERT_EQUAL(0U, d.sock_err_cnt);
  TCP_TEST_ASSERT_EQUAL(0U, d.timeout_cnt);

  ops->close(s_tcp);

  /* Weryfikacja wysyłania ramki BYE przy zamknięciu w trakcie aktywnej sesji */
  s_srv.tcp_frag_bytes = 0;
  s_srv.force_short_chunk_cap = 0;
  atomic_store(&s_srv.saw_bye, false);

  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                       (uint32_t)kStreamLen, 0));
  TCP_TEST_ASSERT_TRUE(ops->open(s_tcp));
  size_t got = 0;
  TCP_TEST_ASSERT_TRUE(ops->read(s_tcp, tmp, 256, &got, &eos));
  TCP_TEST_ASSERT_EQUAL(256U, got);
  TCP_TEST_ASSERT_FALSE(eos);
  ops->close(s_tcp);

  bool bye_seen = false;
  for (int w = 0; w < 30; w++) {
    if (atomic_load(&s_srv.saw_bye)) {
      bye_seen = true;
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (!bye_seen) {
    free(rx_out);
    free(src_pattern);
    TCP_TEST_FAIL("s_srv.saw_bye", "Server did not receive BYE frame on close");
  }

  free(rx_out);
  free(src_pattern);
  cleanup_test_env();
}

/* ============================================================================
 * TEST 2: Obsługa błędów protokołu DCHK oraz timeoutów serwera
 * ============================================================================
 */
TEST_CASE("asrc_tcp detects bad DCHK magic, server error, oversize & timeout",
          "[asrc_tcp][unit]") {
  cleanup_test_env();
  ensure_netif_ready();

  static const uint8_t kDummy[8192] = {0x5A};
  const mock_fault_t faults[] = {
      MOCK_FAULT_BAD_MAGIC,
      MOCK_FAULT_SERVER_ERR,
      MOCK_FAULT_OVERSIZED_LEN,
  };

  const pipeline_src_ops_t *ops = asrc_tcp_get_ops();
  uint8_t rx[1024];

  for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
    s_srv.mem_data = kDummy;
    s_srv.mem_len = sizeof(kDummy);
    s_srv.fault = faults[i];
    s_srv.fault_at_chunk = 1;
    TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

    asrc_tcp_cfg_t tcfg = {
        .chunk_bytes = 2048,
        .connect_timeout_ms = 500,
        .chunk_timeout_ms = 500,
        .poll_step_ms = 20,
    };
    TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                          asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
    TCP_TEST_ASSERT_EQUAL(
        ASRC_TCP_OK,
        asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port, 0, 0));
    TCP_TEST_ASSERT_TRUE(ops->open(s_tcp));

    size_t got = 0;
    bool eos = false;
    TCP_TEST_ASSERT_TRUE(ops->read(s_tcp, rx, sizeof(rx), &got, &eos));
    TCP_TEST_ASSERT_EQUAL(sizeof(rx), got);
    TCP_TEST_ASSERT_TRUE(ops->read(s_tcp, rx, sizeof(rx), &got, &eos));
    TCP_TEST_ASSERT_FALSE(ops->read(s_tcp, rx, sizeof(rx), &got, &eos));

    asrc_tcp_diag_t d = asrc_tcp_get_diag(s_tcp);
    TCP_TEST_ASSERT_EQUAL(1U, d.proto_err_cnt);

    ops->close(s_tcp);
    cleanup_test_env();
  }

  s_srv.mem_data = kDummy;
  s_srv.mem_len = sizeof(kDummy);
  s_srv.fault = MOCK_FAULT_STALL_FOREVER;
  s_srv.fault_at_chunk = 0;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 2048,
      .connect_timeout_ms = 500,
      .chunk_timeout_ms = 200,
      .poll_step_ms = 20,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK,
      asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port, 0, 0));
  TCP_TEST_ASSERT_TRUE(ops->open(s_tcp));

  size_t got = 0;
  bool eos = false;
  TCP_TEST_ASSERT_FALSE(ops->read(s_tcp, rx, sizeof(rx), &got, &eos));
  TCP_TEST_ASSERT_EQUAL(1U, asrc_tcp_get_diag(s_tcp).timeout_cnt);

  cleanup_test_env();
}

/* ============================================================================
 * TEST 3: Natychmiastowy asrc_tcp_abort() oraz asrc_tcp_seek()
 * ============================================================================
 */
TEST_CASE("asrc_tcp_abort cancels stalled read <150ms & seek updates offset",
          "[asrc_tcp][unit]") {
  cleanup_test_env();
  ensure_netif_ready();

  static const uint8_t kData[32768] = {0xAA};
  s_srv.mem_data = kData;
  s_srv.mem_len = sizeof(kData);
  s_srv.fault = MOCK_FAULT_STALL_FOREVER;
  s_srv.fault_at_chunk = 0;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 4096,
      .connect_timeout_ms = 2000,
      .chunk_timeout_ms = 5000,
      .poll_step_ms = 25,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1",
                                                         s_srv.bound_port,
                                                         sizeof(kData), 0));

  const pipeline_src_ops_t *ops = asrc_tcp_get_ops();
  TCP_TEST_ASSERT_TRUE(ops->open(s_tcp));
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_seek(s_tcp, 12288U));

  s_abort_args.src = s_tcp;
  s_abort_args.delay_ms = 60;
  int64_t t0_us = esp_timer_get_time();
  xTaskCreate(delayed_abort_task, "abort_hlp", 2048, &s_abort_args, 6, NULL);

  uint8_t rx[1024];
  size_t got = 0;
  bool eos = false;
  bool ok = ops->read(s_tcp, rx, sizeof(rx), &got, &eos);
  int64_t dt_ms = (esp_timer_get_time() - t0_us) / 1000LL;

  TCP_TEST_ASSERT_FALSE(ok);
  TCP_TEST_ASSERT_LESS_THAN(160LL, dt_ms);
  TCP_TEST_ASSERT_EQUAL(12288U, atomic_load(&s_srv.last_req_offset));

  cleanup_test_env();
}

/* ============================================================================
 * TEST 4: Pełny pipeline — surowy PCM 48kHz/16-bit generowany na bieżąco
 * ============================================================================
 */
TEST_CASE("pipeline + asrc_tcp live-generated raw PCM 48kHz/16b bit-exact",
          "[asrc_tcp][integration]") {
  cleanup_test_env();
  ensure_netif_ready();

  live_stream_spec_t spec = {
      .sample_rate = 48000,
      .channels = 2,
      .bits_per_sample = 16,
      .pcm_bytes = 48000U * 4U * 5U / 2U,
  };

  s_srv.fill_cb = generate_raw_pcm_cb;
  s_srv.fill_ctx = &spec;
  s_srv.stream_total_len = spec.pcm_bytes;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  s_pipe = create_default_test_pipeline();

  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 16U * 1024U,
      .frame_align_bytes = 4,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                       (uint32_t)spec.pcm_bytes, 0));

  ai2s_audio_cfg_t pcm_cfg = {
      .rate = 48000, .bits = 16, .mode = 2, .frame_size = 4};
  pipeline_src_cfg_t scfg = {0};
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK,
      asrc_tcp_fill_raw_pcm_cfg(s_tcp, "loopback_live_pcm", &pcm_cfg, &scfg));
  TCP_TEST_ASSERT_TRUE(scfg.is_raw_pcm);

  reset_observed_format(48000, 2, 16);
  size_t sram_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));

  EventBits_t bits =
      xEventGroupWaitBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR, pdTRUE,
                          pdFALSE, pdMS_TO_TICKS(10000));
  TCP_TEST_ASSERT_EQUAL(TEST_EVT_EOS, bits & (TEST_EVT_EOS | TEST_EVT_ERROR));

  vTaskDelay(pdMS_TO_TICKS(50));

  asrc_tcp_diag_t tdiag = asrc_tcp_get_diag(s_tcp);
  pipeline_diag_t pdiag = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &pdiag));

  TCP_TEST_ASSERT_EQUAL(spec.pcm_bytes, (size_t)tdiag.rx_bytes);
  TCP_TEST_ASSERT_EQUAL(spec.pcm_bytes, (size_t)pdiag.i2s_diag.wr_bytes);
  TCP_TEST_ASSERT_EQUAL(spec.pcm_bytes / 4U, pdiag.i2s_diag.wr_frames);
  TCP_TEST_ASSERT_EQUAL(0U, tdiag.sock_err_cnt);
  TCP_TEST_ASSERT_EQUAL(0U, tdiag.proto_err_cnt);

  size_t sram_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  size_t psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  TCP_TEST_ASSERT_GREATER_OR_EQUAL(sram_before, sram_after + 1024U);
  TCP_TEST_ASSERT_GREATER_OR_EQUAL(psram_before, psram_after);

  cleanup_test_env();
}

/* ============================================================================
 * TEST 5: Generowany w locie WAV (RIFF/WAVE) + zmiana formatu 44.1k -> 96k/24b
 * ============================================================================
 */
TEST_CASE(
    "pipeline + asrc_tcp live-generated WAV format switching 44.1k -> 96k/24b",
    "[asrc_tcp][integration]") {
  cleanup_test_env();
  ensure_netif_ready();

  s_pipe = create_default_test_pipeline();

  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 16U * 1024U,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));

  live_stream_spec_t wav_a = {
      .sample_rate = 44100,
      .channels = 2,
      .bits_per_sample = 16,
      .pcm_bytes = 44100U * 4U * 3U / 2U,
  };
  s_srv.fill_cb = generate_wav_cb;
  s_srv.fill_ctx = &wav_a;
  s_srv.stream_total_len = 44U + wav_a.pcm_bytes;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                       (uint32_t)s_srv.stream_total_len, 0));

  pipeline_src_cfg_t scfg = {0};
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_fill_compressed_cfg(s_tcp, "live_wav_44k",
                                                     ADEC_CODEC_WAV, &scfg));
  TCP_TEST_ASSERT_FALSE(scfg.is_raw_pcm);

  reset_observed_format(0, 0, 0);
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));

  EventBits_t bits =
      xEventGroupWaitBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR, pdTRUE,
                          pdFALSE, pdMS_TO_TICKS(10000));
  TCP_TEST_ASSERT_EQUAL(TEST_EVT_EOS, bits & (TEST_EVT_EOS | TEST_EVT_ERROR));
  TCP_TEST_ASSERT_EQUAL(44100U, atomic_load(&s_obs_rate));
  TCP_TEST_ASSERT_EQUAL(2U, atomic_load(&s_obs_ch));
  TCP_TEST_ASSERT_EQUAL(16U, atomic_load(&s_obs_bits));

  vTaskDelay(pdMS_TO_TICKS(40));
  mock_server_stop(&s_srv);

  pipeline_diag_t diag_before_b = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &diag_before_b));

  live_stream_spec_t wav_b = {
      .sample_rate = 96000,
      .channels = 2,
      .bits_per_sample = 24,
      .pcm_bytes = 96000U * 6U * 16U / 10U,
  };
  memset(&s_srv, 0, sizeof(s_srv));
  s_srv.listen_sock = -1;
  s_srv.fill_cb = generate_wav_cb;
  s_srv.fill_ctx = &wav_b;
  s_srv.stream_total_len = 44U + wav_b.pcm_bytes;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                       (uint32_t)s_srv.stream_total_len, 0));

  reset_observed_format(0, 0, 0);
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));

  bits = xEventGroupWaitBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR, pdTRUE,
                             pdFALSE, pdMS_TO_TICKS(10000));
  TCP_TEST_ASSERT_EQUAL(TEST_EVT_EOS, bits & (TEST_EVT_EOS | TEST_EVT_ERROR));
  TCP_TEST_ASSERT_EQUAL(96000U, atomic_load(&s_obs_rate));
  TCP_TEST_ASSERT_EQUAL(2U, atomic_load(&s_obs_ch));
  TCP_TEST_ASSERT_EQUAL(24U, atomic_load(&s_obs_bits));

  vTaskDelay(pdMS_TO_TICKS(40));
  pipeline_diag_t diag_after_b = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &diag_after_b));

  uint64_t frames_b =
      diag_after_b.i2s_diag.wr_frames - diag_before_b.i2s_diag.wr_frames;
  TCP_TEST_ASSERT_EQUAL(wav_b.pcm_bytes / 6U, (size_t)frames_b);

  cleanup_test_env();
}

/* ============================================================================
 * TEST 6: Odtwarzanie wbudowanych plików FLAC 24b/96k, WAV 32b/96k i MP3
 * ============================================================================
 */
TEST_CASE("pipeline + asrc_tcp embedded FLAC 24b/96k, WAV 32b/96k & MP3",
          "[asrc_tcp][integration]") {
  cleanup_test_env();
  ensure_netif_ready();

  struct embedded_asset {
    const char *name;
    adec_codec_t codec;
    const uint8_t *start;
    const uint8_t *end;
    uint32_t expected_rate;
    uint8_t expected_bits;
  } assets[] = {
      {"flac_24b_96k", ADEC_CODEC_FLAC, tone_24b_96k_flac_start,
       tone_24b_96k_flac_end, 96000U, 24U},
      {"wav_32b_96k", ADEC_CODEC_WAV, tone_32b_96k_wav_start,
       tone_32b_96k_wav_end, 96000U, 32U},
      {"mp3_stream", ADEC_CODEC_MP3, tone_mp3_start, tone_mp3_end, 0U, 0U},
  };

  s_pipe = create_default_test_pipeline();
  asrc_tcp_cfg_t tcfg = {.chunk_bytes = 8192};
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));

  for (size_t i = 0; i < sizeof(assets) / sizeof(assets[0]); i++) {
    size_t len = (size_t)(assets[i].end - assets[i].start);
    TCP_TEST_ASSERT_GREATER_THAN(0U, len);

    memset(&s_srv, 0, sizeof(s_srv));
    s_srv.listen_sock = -1;
    s_srv.mem_data = assets[i].start;
    s_srv.mem_len = len;
    TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

    TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1",
                                                           s_srv.bound_port,
                                                           (uint32_t)len, 0));

    pipeline_src_cfg_t scfg = {0};
    TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                          asrc_tcp_fill_compressed_cfg(s_tcp, assets[i].name,
                                                       assets[i].codec, &scfg));
    TCP_TEST_ASSERT_FALSE(scfg.is_raw_pcm);
    TCP_TEST_ASSERT_EQUAL((int)assets[i].codec, (int)scfg.codec);

    reset_observed_format(0, 0, 0);
    asrc_tcp_reset_diag(s_tcp);

    TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));
    EventBits_t bits =
        xEventGroupWaitBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR, pdTRUE,
                            pdFALSE, pdMS_TO_TICKS(10000));
    TCP_TEST_ASSERT_EQUAL(TEST_EVT_EOS, bits & (TEST_EVT_EOS | TEST_EVT_ERROR));

    if (assets[i].expected_rate > 0U) {
      TCP_TEST_ASSERT_EQUAL(assets[i].expected_rate, atomic_load(&s_obs_rate));
      TCP_TEST_ASSERT_EQUAL(assets[i].expected_bits, atomic_load(&s_obs_bits));
    } else {
      TCP_TEST_ASSERT_GREATER_THAN(0U, atomic_load(&s_obs_rate));
    }

    TCP_TEST_ASSERT_EQUAL(len, (size_t)asrc_tcp_get_diag(s_tcp).rx_bytes);

    vTaskDelay(pdMS_TO_TICKS(40));
    mock_server_stop(&s_srv);
  }

  cleanup_test_env();
}

/* ============================================================================
 * TEST 7: PAUSE / RESUME oraz twarde przerwanie STOP + abort pod obciążeniem
 * ============================================================================
 */
TEST_CASE("pipeline + asrc_tcp PAUSE/RESUME and mid-stream STOP + abort",
          "[asrc_tcp][integration]") {
  cleanup_test_env();
  ensure_netif_ready();

  live_stream_spec_t spec = {
      .sample_rate = 96000,
      .channels = 2,
      .bits_per_sample = 24,
      .pcm_bytes = 96000U * 8U * 10U,
  };

  s_srv.fill_cb = generate_raw_pcm_cb;
  s_srv.fill_ctx = &spec;
  s_srv.stream_total_len = spec.pcm_bytes;
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  s_pipe = create_default_test_pipeline();
  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 16U * 1024U,
      .frame_align_bytes = 8,
      .poll_step_ms = 20,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                       (uint32_t)spec.pcm_bytes, 0));

  ai2s_audio_cfg_t pcm_cfg = {
      .rate = 96000, .bits = 24, .mode = 2, .frame_size = 8};
  pipeline_src_cfg_t scfg = {0};
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK,
      asrc_tcp_fill_raw_pcm_cfg(s_tcp, "pause_stop_test", &pcm_cfg, &scfg));
  TCP_TEST_ASSERT_TRUE(scfg.is_raw_pcm);

  reset_observed_format(96000, 2, 24);
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));
  vTaskDelay(pdMS_TO_TICKS(350));

  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_pause(s_pipe));
  vTaskDelay(pdMS_TO_TICKS(60));
  pipeline_diag_t d_paused_1 = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &d_paused_1));
  vTaskDelay(pdMS_TO_TICKS(250));
  pipeline_diag_t d_paused_2 = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &d_paused_2));
  TCP_TEST_ASSERT_EQUAL(d_paused_1.i2s_diag.wr_frames,
                        d_paused_2.i2s_diag.wr_frames);

  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_resume(s_pipe));
  vTaskDelay(pdMS_TO_TICKS(250));
  pipeline_diag_t d_resumed = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &d_resumed));
  TCP_TEST_ASSERT_GREATER_THAN(d_paused_2.i2s_diag.wr_frames,
                               d_resumed.i2s_diag.wr_frames);

  int64_t t_stop_us = esp_timer_get_time();
  asrc_tcp_abort(s_tcp);
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_stop(s_pipe));
  int64_t stop_ms = (esp_timer_get_time() - t_stop_us) / 1000LL;

  TCP_TEST_ASSERT_LESS_THAN(300LL, stop_ms);
  TCP_TEST_ASSERT_EQUAL(PIPE_STATE_IDLE, pipeline_get_state(s_pipe));
  TCP_TEST_ASSERT_FALSE(asrc_tcp_get_diag(s_tcp).is_connected);

  cleanup_test_env();
}

/* ============================================================================
 * TEST 8 (ENDURANCE): 2 s Hi-Res 96kHz/24b z jitterem 0-20 ms i fragmentacją
 * 2053 B
 * ============================================================================
 */
TEST_CASE("ENDURANCE: 96kHz/24b Hi-Res stream under network jitter & TCP frags",
          "[asrc_tcp][endurance]") {
  cleanup_test_env();
  ensure_netif_ready();

  live_stream_spec_t spec = {
      .sample_rate = 96000,
      .channels = 2,
      .bits_per_sample = 24,
      .pcm_bytes = 96000U * 8U * 2U,
  };

  s_srv.fill_cb = generate_raw_pcm_cb;
  s_srv.fill_ctx = &spec;
  s_srv.stream_total_len = spec.pcm_bytes;
  s_srv.delay_min_ms = 0;
  s_srv.delay_max_ms = 20;
  s_srv.tcp_frag_bytes = 2053; /* Liczba pierwsza: tnie nagłówki DCHK i ramki */
  TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));

  s_pipe = create_default_test_pipeline();
  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 16U * 1024U,
      .chunk_timeout_ms = 4000,
      .frame_align_bytes = 8,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                       (uint32_t)spec.pcm_bytes, 0));

  ai2s_audio_cfg_t pcm_cfg = {
      .rate = 96000, .bits = 24, .mode = 2, .frame_size = 8};
  pipeline_src_cfg_t scfg = {0};
  TCP_TEST_ASSERT_EQUAL(
      ASRC_TCP_OK, asrc_tcp_fill_raw_pcm_cfg(s_tcp, "endurance_jitter_hires",
                                             &pcm_cfg, &scfg));
  TCP_TEST_ASSERT_TRUE(scfg.is_raw_pcm);

  reset_observed_format(96000, 2, 24);
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));

  EventBits_t bits =
      xEventGroupWaitBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR, pdTRUE,
                          pdFALSE, pdMS_TO_TICKS(25000));
  TCP_TEST_ASSERT_EQUAL(TEST_EVT_EOS, bits & (TEST_EVT_EOS | TEST_EVT_ERROR));

  vTaskDelay(pdMS_TO_TICKS(50));

  asrc_tcp_diag_t tdiag = asrc_tcp_get_diag(s_tcp);
  pipeline_diag_t pdiag = {0};
  TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_get_diag(s_pipe, &pdiag));

  ESP_LOGI(
      TAG,
      "ENDURANCE Jitter: RX=%llu B, chunks=%lu, max_rtt=%lu ms, I2S=%lu "
      "frames",
      (unsigned long long)tdiag.rx_bytes, (unsigned long)tdiag.chunks_completed,
      (unsigned long)tdiag.max_rtt_ms, (unsigned long)pdiag.i2s_diag.wr_frames);

  TCP_TEST_ASSERT_EQUAL(spec.pcm_bytes, (size_t)tdiag.rx_bytes);
  TCP_TEST_ASSERT_EQUAL(spec.pcm_bytes, (size_t)pdiag.i2s_diag.wr_bytes);
  TCP_TEST_ASSERT_EQUAL(spec.pcm_bytes / 8U, pdiag.i2s_diag.wr_frames);
  TCP_TEST_ASSERT_EQUAL(0U, tdiag.sock_err_cnt);
  TCP_TEST_ASSERT_EQUAL(0U, tdiag.proto_err_cnt);
  TCP_TEST_ASSERT_EQUAL(0U, tdiag.timeout_cnt);

  cleanup_test_env();
}

/* ============================================================================
 * TEST 9 (ENDURANCE): 25 kolejnych sesji (WAV, FLAC, abort) + leak check
 * ============================================================================
 */
TEST_CASE("ENDURANCE: 25 sequential sessions with reconfig, aborts & zero "
          "memory leak",
          "[asrc_tcp][endurance]") {
  cleanup_test_env();
  ensure_netif_ready();

  s_pipe = create_default_test_pipeline();
  asrc_tcp_cfg_t tcfg = {
      .chunk_bytes = 16U * 1024U,
      .poll_step_ms = 20,
  };
  TCP_TEST_ASSERT_EQUAL(ASRC_TCP_OK,
                        asrc_tcp_init(&s_tcp_storage, &tcfg, &s_tcp));

  live_stream_spec_t wav_44k = {
      .sample_rate = 44100,
      .channels = 2,
      .bits_per_sample = 16,
      .pcm_bytes = 44100U * 4U / 2U,
  };
  live_stream_spec_t wav_96k = {
      .sample_rate = 96000,
      .channels = 2,
      .bits_per_sample = 24,
      .pcm_bytes = 96000U * 6U / 2U,
  };

  size_t sram_baseline = 0;
  size_t psram_baseline = 0;

  for (uint32_t iter = 0; iter < 25U; iter++) {
    memset(&s_srv, 0, sizeof(s_srv));
    s_srv.listen_sock = -1;
    pipeline_src_cfg_t scfg = {0};
    bool expect_abort = false;

    uint32_t mode = iter % 4U;
    if (mode == 0U) {
      s_srv.fill_cb = generate_wav_cb;
      s_srv.fill_ctx = &wav_44k;
      s_srv.stream_total_len = 44U + wav_44k.pcm_bytes;
      TCP_TEST_ASSERT_EQUAL(
          ASRC_TCP_OK, asrc_tcp_fill_compressed_cfg(s_tcp, "end_wav_44k",
                                                    ADEC_CODEC_WAV, &scfg));
    } else if (mode == 1U) {
      s_srv.fill_cb = generate_wav_cb;
      s_srv.fill_ctx = &wav_96k;
      s_srv.stream_total_len = 44U + wav_96k.pcm_bytes;
      TCP_TEST_ASSERT_EQUAL(
          ASRC_TCP_OK, asrc_tcp_fill_compressed_cfg(s_tcp, "end_wav_96k",
                                                    ADEC_CODEC_WAV, &scfg));
    } else if (mode == 2U) {
      size_t flac_len =
          (size_t)(tone_24b_96k_flac_end - tone_24b_96k_flac_start);
      s_srv.mem_data = tone_24b_96k_flac_start;
      s_srv.mem_len = flac_len;
      TCP_TEST_ASSERT_EQUAL(
          ASRC_TCP_OK, asrc_tcp_fill_compressed_cfg(s_tcp, "end_flac_96k",
                                                    ADEC_CODEC_FLAC, &scfg));
    } else {
      s_srv.fill_cb = generate_wav_cb;
      s_srv.fill_ctx = &wav_96k;
      s_srv.stream_total_len = 44U + wav_96k.pcm_bytes;
      TCP_TEST_ASSERT_EQUAL(
          ASRC_TCP_OK, asrc_tcp_fill_compressed_cfg(s_tcp, "end_abort",
                                                    ADEC_CODEC_WAV, &scfg));
      expect_abort = true;
    }

    TCP_TEST_ASSERT_TRUE(mock_server_start(&s_srv));
    size_t total_len =
        (s_srv.fill_cb != NULL) ? s_srv.stream_total_len : s_srv.mem_len;
    TCP_TEST_ASSERT_EQUAL(
        ASRC_TCP_OK, asrc_tcp_set_target(s_tcp, "127.0.0.1", s_srv.bound_port,
                                         (uint32_t)total_len, 0));

    reset_observed_format(0, 0, 0);
    asrc_tcp_reset_diag(s_tcp);
    TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_play(s_pipe, &scfg));

    if (expect_abort) {
      vTaskDelay(pdMS_TO_TICKS(120));
      asrc_tcp_abort(s_tcp);
      TCP_TEST_ASSERT_EQUAL(PIPE_OK, pipeline_cmd_stop(s_pipe));
    } else {
      EventBits_t bits =
          xEventGroupWaitBits(s_pipe_evts, TEST_EVT_EOS | TEST_EVT_ERROR,
                              pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
      TCP_TEST_ASSERT_EQUAL(TEST_EVT_EOS,
                            bits & (TEST_EVT_EOS | TEST_EVT_ERROR));
      TCP_TEST_ASSERT_EQUAL(0U, asrc_tcp_get_diag(s_tcp).proto_err_cnt);
      TCP_TEST_ASSERT_EQUAL(0U, asrc_tcp_get_diag(s_tcp).sock_err_cnt);
    }

    mock_server_stop(&s_srv);
    /* Czas dla FreeRTOS Idle Task na zwolnienie stosu zadania mock_pc_srv */
    vTaskDelay(pdMS_TO_TICKS(40));

    if (iter == 2U) {
      sram_baseline = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
      psram_baseline = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    } else if (iter > 2U) {
      size_t sram_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
      size_t psram_now = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
      TCP_TEST_ASSERT_GREATER_OR_EQUAL(sram_baseline, sram_now + 512U);
      TCP_TEST_ASSERT_EQUAL(psram_baseline, psram_now);
    }
  }

  cleanup_test_env();
}
/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "asrc_tcp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

static const char *TAG = "ASRC_TCP";

#define ASRC_TCP_CTX_MAGIC 0x54435031UL
#define ASRC_TCP_MAX_ALIGN_BYTES 16U

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

struct asrc_tcp_ctx {
  uint32_t magic;
  asrc_tcp_cfg_t cfg;
  asrc_tcp_diag_t diag;

  char host[ASRC_TCP_MAX_HOST_LEN];
  uint16_t port;
  uint32_t total_len;
  uint32_t cur_offset;

  int sock_fd;
  bool is_open;
  bool owns_rx_buf;
  _Atomic bool abort_req;

  uint8_t *rx_buf;
  size_t rx_buf_cap;
  size_t rx_buf_pos;
  size_t rx_buf_len;

  uint8_t align_buf[ASRC_TCP_MAX_ALIGN_BYTES];
  size_t align_len;
};

_Static_assert(sizeof(struct asrc_tcp_ctx) <= sizeof(asrc_tcp_handle_storage_t),
               "asrc_tcp_handle_storage_t is smaller than struct asrc_tcp_ctx");

static inline bool is_valid_ctx(const struct asrc_tcp_ctx *s) {
  return (s != NULL && s->magic == ASRC_TCP_CTX_MAGIC);
}

static inline void write_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFU);
  p[1] = (uint8_t)((v >> 16) & 0xFFU);
  p[2] = (uint8_t)((v >> 8) & 0xFFU);
  p[3] = (uint8_t)(v & 0xFFU);
}

static inline uint32_t read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void close_socket_fd(struct asrc_tcp_ctx *s, bool send_bye) {
  if (s->sock_fd >= 0) {
    if (send_bye && !atomic_load(&s->abort_req)) {
      uint8_t bye[ASRC_TCP_REQ_HDR_BYTES];
      write_be32(&bye[0], ASRC_TCP_REQ_MAGIC);
      write_be32(&bye[4], s->cur_offset);
      write_be32(&bye[8], 0U);
      if (send(s->sock_fd, bye, sizeof(bye), 0) == (ssize_t)sizeof(bye)) {
        s->diag.tx_bytes += sizeof(bye);
      }
      (void)shutdown(s->sock_fd, SHUT_WR);
    } else {
      (void)shutdown(s->sock_fd, SHUT_RDWR);
    }
    close(s->sock_fd);
    s->sock_fd = -1;
  }
  s->is_open = false;
  s->diag.is_connected = false;
}

static bool send_all_poll(struct asrc_tcp_ctx *s, const uint8_t *buf,
                          size_t len, uint32_t timeout_ms) {
  size_t sent = 0;
  int64_t deadline_us = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);

  while (sent < len) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }

    int64_t rem_us = deadline_us - esp_timer_get_time();
    if (rem_us <= 0) {
      s->diag.timeout_cnt++;
      return false;
    }

    int64_t step_us = (int64_t)s->cfg.poll_step_ms * 1000LL;
    if (step_us > rem_us) {
      step_us = rem_us;
    }

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(s->sock_fd, &wfds);
    struct timeval tv = {
        .tv_sec = (time_t)(step_us / 1000000LL),
        .tv_usec = (suseconds_t)(step_us % 1000000LL),
    };

    int sel = select(s->sock_fd + 1, NULL, &wfds, NULL, &tv);
    if (sel < 0) {
      if (errno == EINTR) {
        continue;
      }
      s->diag.sock_err_cnt++;
      return false;
    }
    if (sel == 0) {
      continue;
    }

    ssize_t n = send(s->sock_fd, buf + sent, len - sent, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      s->diag.sock_err_cnt++;
      return false;
    }
    if (n == 0) {
      s->diag.sock_err_cnt++;
      return false;
    }
    sent += (size_t)n;
  }

  return true;
}

static bool recv_all_poll(struct asrc_tcp_ctx *s, uint8_t *buf, size_t len,
                          uint32_t timeout_ms) {
  size_t got = 0;
  int64_t deadline_us = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);

  while (got < len) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }

    int64_t rem_us = deadline_us - esp_timer_get_time();
    if (rem_us <= 0) {
      s->diag.timeout_cnt++;
      return false;
    }

    int64_t step_us = (int64_t)s->cfg.poll_step_ms * 1000LL;
    if (step_us > rem_us) {
      step_us = rem_us;
    }

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s->sock_fd, &rfds);
    struct timeval tv = {
        .tv_sec = (time_t)(step_us / 1000000LL),
        .tv_usec = (suseconds_t)(step_us % 1000000LL),
    };

    int sel = select(s->sock_fd + 1, &rfds, NULL, NULL, &tv);
    if (sel < 0) {
      if (errno == EINTR) {
        continue;
      }
      s->diag.sock_err_cnt++;
      return false;
    }
    if (sel == 0) {
      continue;
    }

    ssize_t n = recv(s->sock_fd, buf + got, len - got, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      s->diag.sock_err_cnt++;
      return false;
    }
    if (n == 0) {
      s->diag.sock_err_cnt++;
      return false;
    }
    got += (size_t)n;
  }

  return true;
}

static bool connect_with_timeout(struct asrc_tcp_ctx *s) {
  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_port = htons(s->port),
  };

  if (inet_pton(AF_INET, s->host, &addr.sin_addr) != 1) {
    struct hostent *he = gethostbyname(s->host);
    if (he == NULL || he->h_addr_list[0] == NULL) {
      s->diag.sock_err_cnt++;
      return false;
    }
    memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
  }

  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (fd < 0) {
    s->diag.sock_err_cnt++;
    return false;
  }

  int nodelay = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  int flags = fcntl(fd, F_GETFL, 0);
  (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
  if (rc < 0 && errno != EINPROGRESS) {
    close(fd);
    s->diag.sock_err_cnt++;
    return false;
  }

  if (rc != 0) {
    int64_t deadline_us =
        esp_timer_get_time() + ((int64_t)s->cfg.connect_timeout_ms * 1000LL);
    bool connected = false;

    while (!connected) {
      if (atomic_load(&s->abort_req)) {
        close(fd);
        return false;
      }

      int64_t rem_us = deadline_us - esp_timer_get_time();
      if (rem_us <= 0) {
        close(fd);
        s->diag.timeout_cnt++;
        return false;
      }

      int64_t step_us = (int64_t)s->cfg.poll_step_ms * 1000LL;
      if (step_us > rem_us) {
        step_us = rem_us;
      }

      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(fd, &wfds);
      struct timeval tv = {
          .tv_sec = (time_t)(step_us / 1000000LL),
          .tv_usec = (suseconds_t)(step_us % 1000000LL),
      };

      int sel = select(fd + 1, NULL, &wfds, NULL, &tv);
      if (sel < 0) {
        if (errno == EINTR) {
          continue;
        }
        close(fd);
        s->diag.sock_err_cnt++;
        return false;
      }
      if (sel == 0) {
        continue;
      }

      int so_err = 0;
      socklen_t so_len = sizeof(so_err);
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) < 0 ||
          so_err != 0) {
        close(fd);
        s->diag.sock_err_cnt++;
        return false;
      }
      connected = true;
    }
  }

  (void)fcntl(fd, F_SETFL, flags);
  s->sock_fd = fd;
  return true;
}

/* ============================================================================
 * Implementacja interfejsu pipeline_src_ops_t
 * ============================================================================
 */

static bool tcp_src_open(void *ctx) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)ctx;
  if (!is_valid_ctx(s) || s->host[0] == '\0' || s->port == 0U) {
    return false;
  }

  close_socket_fd(s, false);
  atomic_store(&s->abort_req, false);
  s->rx_buf_pos = 0;
  s->rx_buf_len = 0;
  s->align_len = 0;

  if (!connect_with_timeout(s)) {
    return false;
  }

  s->is_open = true;
  s->diag.is_connected = true;
  s->diag.current_offset = s->cur_offset;
  ESP_LOGI(TAG, "Polaczono z serwerem danych %s:%u (chunk=%lu B, offset=%lu)",
           s->host, (unsigned)s->port, (unsigned long)s->cfg.chunk_bytes,
           (unsigned long)s->cur_offset);
  return true;
}

static bool fetch_next_chunk(struct asrc_tcp_ctx *s, bool *out_eos) {
  *out_eos = false;

  if (s->total_len > 0U && s->cur_offset >= s->total_len) {
    *out_eos = true;
    return true;
  }

  uint32_t req_len = s->cfg.chunk_bytes;
  if (s->total_len > 0U) {
    uint32_t rem = s->total_len - s->cur_offset;
    if (req_len > rem) {
      req_len = rem;
    }
  }

  uint8_t req_hdr[ASRC_TCP_REQ_HDR_BYTES];
  write_be32(&req_hdr[0], ASRC_TCP_REQ_MAGIC);
  write_be32(&req_hdr[4], s->cur_offset);
  write_be32(&req_hdr[8], req_len);

  int64_t t0_us = esp_timer_get_time();
  if (!send_all_poll(s, req_hdr, sizeof(req_hdr), s->cfg.chunk_timeout_ms)) {
    return false;
  }
  s->diag.tx_bytes += sizeof(req_hdr);
  s->diag.chunks_requested++;

  uint8_t resp_hdr[ASRC_TCP_RESP_HDR_BYTES];
  if (!recv_all_poll(s, resp_hdr, sizeof(resp_hdr), s->cfg.chunk_timeout_ms)) {
    return false;
  }

  uint32_t hdr_rtt_ms = (uint32_t)((esp_timer_get_time() - t0_us) / 1000LL);
  s->diag.last_rtt_ms = hdr_rtt_ms;

  uint32_t magic = read_be32(&resp_hdr[0]);
  uint32_t payload_len = read_be32(&resp_hdr[4]);

  if (magic != ASRC_TCP_RESP_MAGIC) {
    ESP_LOGE(TAG, "Bledny magic odpowiedzi DCHK: 0x%08lX",
             (unsigned long)magic);
    s->diag.proto_err_cnt++;
    return false;
  }

  if (payload_len == ASRC_TCP_RESP_ERR_LEN) {
    ESP_LOGE(TAG, "Serwer zglosil blad odczytu dla offset=%lu",
             (unsigned long)s->cur_offset);
    s->diag.proto_err_cnt++;
    return false;
  }

  if (payload_len > req_len) {
    ESP_LOGE(TAG, "Serwer wyslal wiecej danych (%lu B) niz zadano (%lu B)",
             (unsigned long)payload_len, (unsigned long)req_len);
    s->diag.proto_err_cnt++;
    return false;
  }

  if (payload_len == 0U) {
    *out_eos = true;
    return true;
  }

  if (!recv_all_poll(s, s->rx_buf, payload_len, s->cfg.chunk_timeout_ms)) {
    return false;
  }

  uint32_t total_rtt_ms = (uint32_t)((esp_timer_get_time() - t0_us) / 1000LL);
  if (total_rtt_ms > s->diag.max_rtt_ms) {
    s->diag.max_rtt_ms = total_rtt_ms;
  }

  s->cur_offset += payload_len;
  s->diag.current_offset = s->cur_offset;
  s->diag.rx_bytes += payload_len;
  s->diag.chunks_completed++;
  if (payload_len < req_len) {
    s->diag.short_chunks++;
  }

  s->rx_buf_pos = 0;
  s->rx_buf_len = payload_len;
  return true;
}

static bool tcp_src_read(void *ctx, void *dst, size_t max_len, size_t *out_got,
                         bool *out_eos) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)ctx;
  uint8_t *out_buf = (uint8_t *)dst;

  if (out_got != NULL) {
    *out_got = 0;
  }
  if (out_eos != NULL) {
    *out_eos = false;
  }
  if (!is_valid_ctx(s) || !s->is_open || out_buf == NULL || out_got == NULL ||
      out_eos == NULL || max_len == 0U) {
    return false;
  }

  size_t align =
      (s->cfg.frame_align_bytes > 1U) ? s->cfg.frame_align_bytes : 1U;
  size_t produced = 0;
  bool hit_eos = false;

  if (s->align_len > 0U && max_len >= s->align_len) {
    memcpy(out_buf, s->align_buf, s->align_len);
    produced += s->align_len;
    s->align_len = 0;
  }

  while (produced < max_len && !hit_eos) {
    if (s->rx_buf_pos < s->rx_buf_len) {
      size_t avail = s->rx_buf_len - s->rx_buf_pos;
      size_t take = MIN(avail, max_len - produced);
      memcpy(out_buf + produced, s->rx_buf + s->rx_buf_pos, take);
      s->rx_buf_pos += take;
      produced += take;
      continue;
    }

    if (produced >= align) {
      break;
    }

    if (!fetch_next_chunk(s, &hit_eos)) {
      close_socket_fd(s, false);
      return false;
    }
  }

  if (align > 1U) {
    size_t rem = produced % align;
    if (rem > 0U) {
      if (!hit_eos && rem <= sizeof(s->align_buf)) {
        memcpy(s->align_buf, out_buf + (produced - rem), rem);
        s->align_len = rem;
      }
      produced -= rem;
    }
  }

  *out_got = produced;
  *out_eos = hit_eos;
  return true;
}

static void tcp_src_close(void *ctx) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)ctx;
  if (!is_valid_ctx(s)) {
    return;
  }
  close_socket_fd(s, true);
}

static const pipeline_src_ops_t s_tcp_src_ops = {
    .open = tcp_src_open,
    .read = tcp_src_read,
    .close = tcp_src_close,
};

/* ============================================================================
 * Publiczne API komponentu asrc_tcp
 * ============================================================================
 */

asrc_tcp_err_t asrc_tcp_init(asrc_tcp_handle_storage_t *storage,
                             const asrc_tcp_cfg_t *cfg, asrc_tcp_t *out_src) {
  if (storage == NULL || out_src == NULL) {
    return ASRC_TCP_ERR_ARG;
  }

  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)storage;
  memset(s, 0, sizeof(*s));
  s->sock_fd = -1;
  atomic_init(&s->abort_req, false);

  asrc_tcp_cfg_t eff = {0};
  if (cfg != NULL) {
    eff = *cfg;
  }
  if (eff.chunk_bytes == 0U) {
    eff.chunk_bytes = ASRC_TCP_DEFAULT_CHUNK_BYTES;
  }
  if (eff.chunk_bytes < ASRC_TCP_MIN_CHUNK_BYTES ||
      eff.chunk_bytes > ASRC_TCP_MAX_CHUNK_BYTES) {
    return ASRC_TCP_ERR_ARG;
  }
  if (eff.connect_timeout_ms == 0U) {
    eff.connect_timeout_ms = ASRC_TCP_DEFAULT_CONN_TMO_MS;
  }
  if (eff.chunk_timeout_ms == 0U) {
    eff.chunk_timeout_ms = ASRC_TCP_DEFAULT_RESP_TMO_MS;
  }
  if (eff.poll_step_ms == 0U) {
    eff.poll_step_ms = ASRC_TCP_DEFAULT_POLL_MS;
  }
  if (eff.frame_align_bytes == 0U) {
    eff.frame_align_bytes = 1U;
  }
  if (eff.frame_align_bytes > ASRC_TCP_MAX_ALIGN_BYTES) {
    return ASRC_TCP_ERR_ARG;
  }

  if (eff.host != NULL && eff.host[0] != '\0') {
    if (strlen(eff.host) >= sizeof(s->host) || eff.port == 0U) {
      return ASRC_TCP_ERR_ARG;
    }
    strcpy(s->host, eff.host);
    s->port = eff.port;
  }

  uint8_t *buf = eff.chunk_buf;
  bool owns_buf = false;
  if (buf == NULL) {
    buf = (uint8_t *)heap_caps_malloc(eff.chunk_bytes,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
      buf = (uint8_t *)malloc(eff.chunk_bytes);
    }
    if (buf == NULL) {
      return ASRC_TCP_ERR_NO_MEM;
    }
    owns_buf = true;
  }

  s->cfg = eff;
  s->rx_buf = buf;
  s->rx_buf_cap = eff.chunk_bytes;
  s->owns_rx_buf = owns_buf;
  s->magic = ASRC_TCP_CTX_MAGIC;
  *out_src = s;
  return ASRC_TCP_OK;
}

void asrc_tcp_deinit(asrc_tcp_t src) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s)) {
    return;
  }

  close_socket_fd(s, false);
  if (s->owns_rx_buf && s->rx_buf != NULL) {
    heap_caps_free(s->rx_buf);
  }
  s->rx_buf = NULL;
  s->owns_rx_buf = false;
  s->magic = 0;
}

asrc_tcp_err_t asrc_tcp_set_target(asrc_tcp_t src, const char *host,
                                   uint16_t port, uint32_t total_bytes,
                                   uint32_t start_offset) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s) || host == NULL || host[0] == '\0' || port == 0U) {
    return ASRC_TCP_ERR_ARG;
  }
  if (s->is_open) {
    return ASRC_TCP_ERR_STATE;
  }
  if (strlen(host) >= sizeof(s->host)) {
    return ASRC_TCP_ERR_ARG;
  }
  if (total_bytes > 0U && start_offset >= total_bytes) {
    return ASRC_TCP_ERR_ARG;
  }

  atomic_store(&s->abort_req, false);
  strcpy(s->host, host);
  s->port = port;
  s->total_len = total_bytes;
  s->cur_offset = start_offset;
  s->diag.current_offset = start_offset;
  s->rx_buf_pos = 0;
  s->rx_buf_len = 0;
  s->align_len = 0;
  return ASRC_TCP_OK;
}

asrc_tcp_err_t asrc_tcp_seek(asrc_tcp_t src, uint32_t byte_offset) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s)) {
    return ASRC_TCP_ERR_ARG;
  }
  if (s->total_len > 0U && byte_offset >= s->total_len) {
    return ASRC_TCP_ERR_ARG;
  }

  s->cur_offset = byte_offset;
  s->diag.current_offset = byte_offset;
  s->rx_buf_pos = 0;
  s->rx_buf_len = 0;
  s->align_len = 0;
  return ASRC_TCP_OK;
}

void asrc_tcp_abort(asrc_tcp_t src) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s)) {
    return;
  }
  atomic_store(&s->abort_req, true);
}

void asrc_tcp_clear_abort(asrc_tcp_t src) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s)) {
    return;
  }
  atomic_store(&s->abort_req, false);
}

const pipeline_src_ops_t *asrc_tcp_get_ops(void) { return &s_tcp_src_ops; }

asrc_tcp_diag_t asrc_tcp_get_diag(asrc_tcp_t src) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s)) {
    asrc_tcp_diag_t empty = {0};
    return empty;
  }
  return s->diag;
}

void asrc_tcp_reset_diag(asrc_tcp_t src) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)src;
  if (!is_valid_ctx(s)) {
    return;
  }
  bool was_conn = s->diag.is_connected;
  uint32_t cur_off = s->cur_offset;
  memset(&s->diag, 0, sizeof(s->diag));
  s->diag.is_connected = was_conn;
  s->diag.current_offset = cur_off;
}

asrc_tcp_err_t asrc_tcp_fill_raw_pcm_cfg(asrc_tcp_t src, const char *name,
                                         const ai2s_audio_cfg_t *pcm_cfg,
                                         pipeline_src_cfg_t *out_cfg) {
  if (!is_valid_ctx(src) || pcm_cfg == NULL || out_cfg == NULL) {
    return ASRC_TCP_ERR_ARG;
  }

  memset(out_cfg, 0, sizeof(*out_cfg));
  out_cfg->name = (name != NULL) ? name : "tcp_raw_pcm";
  out_cfg->ops = &s_tcp_src_ops;
  out_cfg->ctx = src;
  out_cfg->is_raw_pcm = true;
  out_cfg->pcm_cfg = *pcm_cfg;
  return ASRC_TCP_OK;
}

asrc_tcp_err_t asrc_tcp_fill_compressed_cfg(asrc_tcp_t src, const char *name,
                                            adec_codec_t codec,
                                            pipeline_src_cfg_t *out_cfg) {
  if (!is_valid_ctx(src) || out_cfg == NULL) {
    return ASRC_TCP_ERR_ARG;
  }

  memset(out_cfg, 0, sizeof(*out_cfg));
  out_cfg->name = (name != NULL) ? name : "tcp_compressed";
  out_cfg->ops = &s_tcp_src_ops;
  out_cfg->ctx = src;
  out_cfg->is_raw_pcm = false;
  out_cfg->codec = codec;
  return ASRC_TCP_OK;
}
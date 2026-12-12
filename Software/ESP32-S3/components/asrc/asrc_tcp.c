/**
 * @file asrc_tcp.c
 * @brief Implementacja klienta TCP audio w modelu PULL (GCHK/DCHK) - wariant
 * zero-copy.
 */

#include "asrc_tcp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <unistd.h>

#define ASRC_TCP_CTX_MAGIC 0x54435031UL
#define ASRC_TCP_MAX_ALIGN_BYTES 16U
#define ASRC_TCP_MAX_CHUNK_RETRIES 3U

#define ASRC_TCP_PREFERRED_CHUNK_BYTES (32U * 1024U)
#define ASRC_TCP_MIN_SAFE_RESP_TMO_MS 8000U
#define ASRC_TCP_SO_RCVBUF_BYTES (64U * 1024U)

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
  _Atomic bool abort_req;

  uint32_t chunk_rem_bytes;
  int64_t chunk_t0_us;
  bool chunk_short;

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
  s->chunk_rem_bytes = 0U;
  s->chunk_short = false;
}

static bool send_all_blocking(struct asrc_tcp_ctx *s, const uint8_t *buf,
                              size_t len, uint32_t timeout_ms) {
  size_t sent = 0;
  int64_t deadline_us = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);

  while (sent < len) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }
    if (esp_timer_get_time() >= deadline_us) {
      s->diag.timeout_cnt++;
      ASRC_LOGE("send timeout at offset=%lu (%u/%u B)",
                (unsigned long)s->cur_offset, (unsigned)sent, (unsigned)len);
      return false;
    }

    ssize_t n = send(s->sock_fd, buf + sent, len - sent, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      s->diag.sock_err_cnt++;
      ASRC_LOGE("send error errno=%d at offset=%lu", errno,
                (unsigned long)s->cur_offset);
      return false;
    }
    if (n == 0) {
      s->diag.sock_err_cnt++;
      ASRC_LOGE("send returned 0 (peer closed) at offset=%lu",
                (unsigned long)s->cur_offset);
      return false;
    }
    sent += (size_t)n;
  }

  return true;
}

static bool recv_all_blocking(struct asrc_tcp_ctx *s, uint8_t *buf, size_t len,
                              uint32_t timeout_ms) {
  size_t got = 0;
  int64_t deadline_us = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);

  while (got < len) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }
    if (esp_timer_get_time() >= deadline_us) {
      s->diag.timeout_cnt++;
      ASRC_LOGE("recv timeout at offset=%lu (%u/%u B)",
                (unsigned long)s->cur_offset, (unsigned)got, (unsigned)len);
      return false;
    }

    ssize_t n = recv(s->sock_fd, buf + got, len - got, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      s->diag.sock_err_cnt++;
      ASRC_LOGE("recv error errno=%d at offset=%lu", errno,
                (unsigned long)s->cur_offset);
      return false;
    }
    if (n == 0) {
      s->diag.sock_err_cnt++;
      ASRC_LOGE("Peer closed socket (EOF without DCHK 0) at offset=%lu",
                (unsigned long)s->cur_offset);
      return false;
    }
    got += (size_t)n;
  }

  return true;
}

/* Odbiera bezpośrednio do dst: czeka na pierwszy pakiet, a następnie dopiera
 * wszystkie segmenty czekające już w kolejce lwIP bez blokowania. */
static bool recv_into_dst(struct asrc_tcp_ctx *s, uint8_t *buf,
                          size_t max_bytes, uint32_t timeout_ms,
                          size_t *out_got) {
  *out_got = 0U;
  size_t got = 0U;
  int64_t deadline_us = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);

  while (got == 0U) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }
    if (esp_timer_get_time() >= deadline_us) {
      s->diag.timeout_cnt++;
      ASRC_LOGE("recv timeout at offset=%lu (0/%u B)",
                (unsigned long)s->cur_offset, (unsigned)max_bytes);
      return false;
    }

    ssize_t n = recv(s->sock_fd, buf, max_bytes, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      s->diag.sock_err_cnt++;
      ASRC_LOGE("recv error errno=%d at offset=%lu", errno,
                (unsigned long)s->cur_offset);
      return false;
    }
    if (n == 0) {
      s->diag.sock_err_cnt++;
      ASRC_LOGE("Peer closed socket (EOF without DCHK 0) at offset=%lu",
                (unsigned long)s->cur_offset);
      return false;
    }
    got = (size_t)n;
  }

#ifdef MSG_DONTWAIT
  while (got < max_bytes && !atomic_load(&s->abort_req)) {
    ssize_t n = recv(s->sock_fd, buf + got, max_bytes - got, MSG_DONTWAIT);
    if (n > 0) {
      got += (size_t)n;
      continue;
    }
    break;
  }
#endif

  *out_got = got;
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

  int keepalive = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));

  int rcvbuf = (int)ASRC_TCP_SO_RCVBUF_BYTES;
  if ((uint32_t)rcvbuf < (s->cfg.chunk_bytes * 2U)) {
    rcvbuf = (int)(s->cfg.chunk_bytes * 2U);
  }
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

#ifdef TCP_QUICKACK
  int quickack = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &quickack, sizeof(quickack));
#endif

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

      int step_ms = (int)s->cfg.poll_step_ms;
      if (step_ms < (int)portTICK_PERIOD_MS) {
        step_ms = (int)portTICK_PERIOD_MS;
      }
      int rem_ms = (int)(rem_us / 1000LL);
      if (rem_ms < 1) {
        rem_ms = 1;
      }
      if (step_ms > rem_ms) {
        step_ms = rem_ms;
      }

      struct pollfd pfd = {
          .fd = fd,
          .events = POLLOUT,
          .revents = 0,
      };

      int prc = poll(&pfd, 1, step_ms);
      if (prc < 0) {
        if (errno == EINTR) {
          continue;
        }
        close(fd);
        s->diag.sock_err_cnt++;
        return false;
      }
      if (prc == 0) {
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

  /* Powrót do trybu blokującego + krokowy timeout >= 1 tick FreeRTOS */
  (void)fcntl(fd, F_SETFL, flags);
  uint32_t step_ms = s->cfg.poll_step_ms;
  if (step_ms < (uint32_t)portTICK_PERIOD_MS) {
    step_ms = (uint32_t)portTICK_PERIOD_MS;
  }
  struct timeval step_tv = {
      .tv_sec = (time_t)(step_ms / 1000U),
      .tv_usec = (suseconds_t)((step_ms % 1000U) * 1000U),
  };
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &step_tv, sizeof(step_tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &step_tv, sizeof(step_tv));

  s->sock_fd = fd;
  return true;
}

static bool reconnect_stream(struct asrc_tcp_ctx *s, uint32_t attempt) {
  if (atomic_load(&s->abort_req)) {
    return false;
  }
  ASRC_LOGW("Reconnecting stream at offset=%lu (retry %lu/%lu)",
            (unsigned long)s->cur_offset, (unsigned long)attempt,
            (unsigned long)ASRC_TCP_MAX_CHUNK_RETRIES);
  close_socket_fd(s, false);
  vTaskDelay(pdMS_TO_TICKS(100U * attempt));
  if (atomic_load(&s->abort_req) || !connect_with_timeout(s)) {
    return false;
  }
  s->is_open = true;
  s->diag.is_connected = true;
  return true;
}

/* Wysyła żądanie GCHK i odbiera wyłącznie 8-bajtowy nagłówek DCHK. */
static bool start_next_chunk(struct asrc_tcp_ctx *s, bool *out_eos) {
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
  if (!send_all_blocking(s, req_hdr, sizeof(req_hdr),
                         s->cfg.chunk_timeout_ms)) {
    return false;
  }
  s->diag.tx_bytes += sizeof(req_hdr);
  s->diag.chunks_requested++;

  uint8_t resp_hdr[ASRC_TCP_RESP_HDR_BYTES];
  if (!recv_all_blocking(s, resp_hdr, sizeof(resp_hdr),
                         s->cfg.chunk_timeout_ms)) {
    return false;
  }

  s->diag.last_rtt_ms = (uint32_t)((esp_timer_get_time() - t0_us) / 1000LL);

  uint32_t magic = read_be32(&resp_hdr[0]);
  uint32_t payload_len = read_be32(&resp_hdr[4]);

  if (magic != ASRC_TCP_RESP_MAGIC) {
    ASRC_LOGE("Invalid DCHK magic: 0x%08lX", (unsigned long)magic);
    s->diag.proto_err_cnt++;
    return false;
  }

  if (payload_len == ASRC_TCP_RESP_ERR_LEN) {
    ASRC_LOGE("Server reported read error at offset=%lu",
              (unsigned long)s->cur_offset);
    s->diag.proto_err_cnt++;
    return false;
  }

  if (payload_len > req_len) {
    ASRC_LOGE("Server sent %lu B > requested %lu B", (unsigned long)payload_len,
              (unsigned long)req_len);
    s->diag.proto_err_cnt++;
    return false;
  }

  if (payload_len == 0U) {
    *out_eos = true;
    return true;
  }

  s->chunk_t0_us = t0_us;
  s->chunk_rem_bytes = payload_len;
  s->chunk_short = (payload_len < req_len);
  return true;
}

/* ============================================================================
 * Implementacja tablicy operacji asrc_tcp_ops_t
 * ============================================================================
 */

static bool tcp_src_open(void *ctx) {
  struct asrc_tcp_ctx *s = (struct asrc_tcp_ctx *)ctx;
  if (!is_valid_ctx(s) || s->host[0] == '\0' || s->port == 0U) {
    return false;
  }

  close_socket_fd(s, false);
  atomic_store(&s->abort_req, false);
  s->chunk_rem_bytes = 0U;
  s->chunk_short = false;
  s->align_len = 0U;

  if (!connect_with_timeout(s)) {
    return false;
  }

  s->is_open = true;
  s->diag.is_connected = true;
  s->diag.current_offset = s->cur_offset;
  ASRC_LOGI("Connected to %s:%u (zero-copy, chunk=%lu B, offset=%lu)", s->host,
            (unsigned)s->port, (unsigned long)s->cfg.chunk_bytes,
            (unsigned long)s->cur_offset);
  return true;
}

static bool recover_connection(struct asrc_tcp_ctx *s, uint32_t *retries) {
  while (!atomic_load(&s->abort_req) && *retries < ASRC_TCP_MAX_CHUNK_RETRIES) {
    (*retries)++;
    if (reconnect_stream(s, *retries)) {
      return true;
    }
  }
  close_socket_fd(s, false);
  return false;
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
  if (!is_valid_ctx(s) || !s->is_open || s->sock_fd < 0 || out_buf == NULL ||
      out_got == NULL || out_eos == NULL || max_len == 0U) {
    return false;
  }

  size_t align =
      (s->cfg.frame_align_bytes > 1U) ? s->cfg.frame_align_bytes : 1U;
  size_t produced = 0;
  bool hit_eos = false;
  uint32_t retries = 0;

  if (s->align_len > 0U && max_len >= s->align_len) {
    memcpy(out_buf, s->align_buf, s->align_len);
    produced += s->align_len;
    s->align_len = 0;
  }

  while (produced < max_len && !hit_eos) {
    if (atomic_load(&s->abort_req)) {
      close_socket_fd(s, false);
      return false;
    }

    if (s->chunk_rem_bytes == 0U) {
      if (produced >= align) {
        break;
      }

      if (!start_next_chunk(s, &hit_eos)) {
        if (!recover_connection(s, &retries)) {
          return false;
        }
        continue;
      }

      retries = 0;
      if (hit_eos) {
        break;
      }
    }

    size_t want = MIN((size_t)s->chunk_rem_bytes, max_len - produced);
    size_t got = 0;
    if (!recv_into_dst(s, out_buf + produced, want, s->cfg.chunk_timeout_ms,
                       &got)) {
      if (!recover_connection(s, &retries)) {
        return false;
      }
      continue;
    }

    retries = 0;
    s->cur_offset += (uint32_t)got;
    s->diag.current_offset = s->cur_offset;
    s->diag.rx_bytes += (uint64_t)got;
    s->chunk_rem_bytes -= (uint32_t)got;
    produced += got;

    if (s->chunk_rem_bytes == 0U) {
      uint32_t total_rtt_ms =
          (uint32_t)((esp_timer_get_time() - s->chunk_t0_us) / 1000LL);
      s->diag.last_rtt_ms = total_rtt_ms;
      if (total_rtt_ms > s->diag.max_rtt_ms) {
        s->diag.max_rtt_ms = total_rtt_ms;
      }
      s->diag.chunks_completed++;
      if (s->chunk_short) {
        s->diag.short_chunks++;
      }
    }

    if (produced >= align) {
      break;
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

static const asrc_tcp_ops_t s_tcp_src_ops = {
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
  if (out_src != NULL) {
    *out_src = NULL;
  }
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
  (void)eff.chunk_buf; /* Nie używane w wariancie zero-copy */

  if (eff.chunk_bytes == 0U) {
    eff.chunk_bytes =
        (ASRC_TCP_PREFERRED_CHUNK_BYTES <= ASRC_TCP_MAX_CHUNK_BYTES)
            ? ASRC_TCP_PREFERRED_CHUNK_BYTES
            : ASRC_TCP_DEFAULT_CHUNK_BYTES;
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
  if (eff.chunk_timeout_ms < ASRC_TCP_MIN_SAFE_RESP_TMO_MS) {
    eff.chunk_timeout_ms = ASRC_TCP_MIN_SAFE_RESP_TMO_MS;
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

  s->cfg = eff;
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
  s->chunk_rem_bytes = 0U;
  s->chunk_short = false;
  s->align_len = 0U;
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

  bool need_reconnect = (s->is_open && s->chunk_rem_bytes > 0U);
  s->cur_offset = byte_offset;
  s->diag.current_offset = byte_offset;
  s->chunk_rem_bytes = 0U;
  s->chunk_short = false;
  s->align_len = 0U;

  if (need_reconnect) {
    close_socket_fd(s, false);
    if (connect_with_timeout(s)) {
      s->is_open = true;
      s->diag.is_connected = true;
    }
  }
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

const asrc_tcp_ops_t *asrc_tcp_get_ops(void) { return &s_tcp_src_ops; }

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

const char *asrc_tcp_err_to_str(asrc_tcp_err_t err) {
  switch (err) {
  case ASRC_TCP_OK:
    return "OK";
  case ASRC_TCP_ERR_ARG:
    return "INVALID_ARG";
  case ASRC_TCP_ERR_STATE:
    return "STATE";
  case ASRC_TCP_ERR_NO_MEM:
    return "NO_MEM";
  case ASRC_TCP_ERR_NET:
    return "NET_ERR";
  case ASRC_TCP_ERR_TIMEOUT:
    return "TIMEOUT";
  case ASRC_TCP_ERR_PROTO:
    return "PROTO_ERR";
  case ASRC_TCP_ERR_ABORTED:
    return "ABORTED";
  default:
    return "UNKNOWN";
  }
}
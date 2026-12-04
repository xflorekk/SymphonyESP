/*
 * SPDX-FileCopyrightText: 2026 Maciek Pollok
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file asrc_tcp.c
 * @brief Implementacja źródła strumienia audio TCP (SERVER / CLIENT).
 */

#include "asrc_tcp.h"

#include <errno.h>
#include <esp_log.h>
#include <fcntl.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <string.h>
#include <sys/select.h>

static const char *TAG = "ASRC_TCP";

#define ASRC_TCP_DEBUG 1
#if ASRC_TCP_DEBUG
#define TCP_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#define TCP_LOGW(...) ESP_LOGW(TAG, __VA_ARGS__)
#define TCP_LOGE(...) ESP_LOGE(TAG, __VA_ARGS__)
#else
#define TCP_LOGI(...)                                                          \
  do {                                                                         \
  } while (0)
#define TCP_LOGW(...)                                                          \
  do {                                                                         \
  } while (0)
#define TCP_LOGE(...)                                                          \
  do {                                                                         \
  } while (0)
#endif

#define ASRC_TCP_DEFAULT_CONNECT_TIMEOUT_MS 5000U
#define ASRC_TCP_DEFAULT_RECV_TIMEOUT_MS 200U
#define ASRC_TCP_MAX_ALIGN_BYTES 16U

struct asrc_tcp_s {
  asrc_tcp_cfg_t cfg;
  asrc_tcp_diag_t diag;
  int listen_fd;
  int client_fd;
  uint8_t align_buf[ASRC_TCP_MAX_ALIGN_BYTES];
  size_t align_len;
  bool initialized;
};

_Static_assert(sizeof(struct asrc_tcp_s) <= sizeof(asrc_tcp_handle_storage_t),
               "ASRC_TCP_STORAGE_SIZE too small");

/* ====================================================================
 * 1. Funkcje pomocnicze gniazd BSD
 * ==================================================================== */

static void close_fd_safe(int *fd) {
  if (fd && *fd >= 0) {
    shutdown(*fd, SHUT_RDWR);
    close(*fd);
    *fd = -1;
  }
}

static bool validate_cfg(const asrc_tcp_cfg_t *cfg) {
  if (!cfg) {
    return false;
  }
  if (cfg->mode != ASRC_TCP_MODE_SERVER && cfg->mode != ASRC_TCP_MODE_CLIENT) {
    return false;
  }
  if (cfg->port == 0U) {
    return false;
  }
  if (cfg->frame_align_bytes > ASRC_TCP_MAX_ALIGN_BYTES) {
    return false;
  }
  if (cfg->mode == ASRC_TCP_MODE_CLIENT) {
    size_t host_len = strnlen(cfg->host, sizeof(cfg->host));
    if (host_len == 0U || host_len >= sizeof(cfg->host)) {
      return false;
    }
  }
  return true;
}

static void apply_cfg_with_defaults(asrc_tcp_cfg_t *dst,
                                    const asrc_tcp_cfg_t *src) {
  *dst = *src;
  if (dst->connect_timeout_ms == 0U) {
    dst->connect_timeout_ms = ASRC_TCP_DEFAULT_CONNECT_TIMEOUT_MS;
  }
  if (dst->recv_timeout_ms == 0U) {
    dst->recv_timeout_ms = ASRC_TCP_DEFAULT_RECV_TIMEOUT_MS;
  }
}

static bool configure_client_socket(int fd, uint32_t recv_timeout_ms) {
  int nodelay = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  struct timeval tv = {
      .tv_sec = (time_t)(recv_timeout_ms / 1000U),
      .tv_usec = (suseconds_t)((recv_timeout_ms % 1000U) * 1000U),
  };
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
    TCP_LOGE("setsockopt(SO_RCVTIMEO) failed: errno=%d", errno);
    return false;
  }
  return true;
}

static bool open_server_socket(struct asrc_tcp_s *s) {
  int lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (lfd < 0) {
    TCP_LOGE("socket() failed: errno=%d", errno);
    return false;
  }

  int reuse = 1;
  setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_port = htons(s->cfg.port),
      .sin_addr.s_addr = htonl(INADDR_ANY),
  };

  if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    TCP_LOGE("bind(port=%u) failed: errno=%d", (unsigned)s->cfg.port, errno);
    close_fd_safe(&lfd);
    return false;
  }

  if (listen(lfd, 1) < 0) {
    TCP_LOGE("listen() failed: errno=%d", errno);
    close_fd_safe(&lfd);
    return false;
  }

  s->listen_fd = lfd;
  TCP_LOGI("Listening on TCP port %u (timeout=%u ms)...", (unsigned)s->cfg.port,
           (unsigned)s->cfg.connect_timeout_ms);

  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(lfd, &rfds);

  struct timeval tv = {
      .tv_sec = (time_t)(s->cfg.connect_timeout_ms / 1000U),
      .tv_usec = (suseconds_t)((s->cfg.connect_timeout_ms % 1000U) * 1000U),
  };

  int sel = select(lfd + 1, &rfds, NULL, NULL, &tv);
  if (sel <= 0) {
    TCP_LOGW("accept() timeout or error on port %u (sel=%d, errno=%d)",
             (unsigned)s->cfg.port, sel, errno);
    close_fd_safe(&s->listen_fd);
    return false;
  }

  struct sockaddr_in peer_addr = {0};
  socklen_t peer_len = sizeof(peer_addr);
  int cfd = accept(lfd, (struct sockaddr *)&peer_addr, &peer_len);

  /* Zamykamy gniazdo nasłuchujące — obsługujemy jednego klienta na strumień */
  close_fd_safe(&s->listen_fd);

  if (cfd < 0) {
    TCP_LOGE("accept() failed: errno=%d", errno);
    return false;
  }

  if (!configure_client_socket(cfd, s->cfg.recv_timeout_ms)) {
    close_fd_safe(&cfd);
    return false;
  }

  s->client_fd = cfd;
  TCP_LOGI("Client connected from %s:%u", inet_ntoa(peer_addr.sin_addr),
           (unsigned)ntohs(peer_addr.sin_port));
  return true;
}

static bool open_client_socket(struct asrc_tcp_s *s) {
  struct addrinfo hints = {
      .ai_family = AF_INET,
      .ai_socktype = SOCK_STREAM,
  };
  struct addrinfo *res = NULL;
  char port_str[8];
  snprintf(port_str, sizeof(port_str), "%u", (unsigned)s->cfg.port);

  int gai_err = getaddrinfo(s->cfg.host, port_str, &hints, &res);
  if (gai_err != 0 || !res) {
    TCP_LOGE("getaddrinfo(%s:%s) failed: err=%d", s->cfg.host, port_str,
             gai_err);
    return false;
  }

  int cfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (cfd < 0) {
    TCP_LOGE("socket() failed: errno=%d", errno);
    freeaddrinfo(res);
    return false;
  }

  /* Nieblokujący connect() z kontrolowanym timeoutem przez select() */
  int flags = fcntl(cfd, F_GETFL, 0);
  fcntl(cfd, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(cfd, res->ai_addr, res->ai_addrlen);
  freeaddrinfo(res);

  if (rc < 0 && errno != EINPROGRESS) {
    TCP_LOGE("connect(%s:%u) failed: errno=%d", s->cfg.host,
             (unsigned)s->cfg.port, errno);
    close_fd_safe(&cfd);
    return false;
  }

  if (rc != 0) {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(cfd, &wfds);

    struct timeval tv = {
        .tv_sec = (time_t)(s->cfg.connect_timeout_ms / 1000U),
        .tv_usec = (suseconds_t)((s->cfg.connect_timeout_ms % 1000U) * 1000U),
    };

    int sel = select(cfd + 1, NULL, &wfds, NULL, &tv);
    if (sel <= 0) {
      TCP_LOGW("connect(%s:%u) timeout (sel=%d)", s->cfg.host,
               (unsigned)s->cfg.port, sel);
      close_fd_safe(&cfd);
      return false;
    }

    int so_err = 0;
    socklen_t so_len = sizeof(so_err);
    if (getsockopt(cfd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) < 0 ||
        so_err != 0) {
      TCP_LOGE("connect(%s:%u) SO_ERROR=%d", s->cfg.host, (unsigned)s->cfg.port,
               so_err);
      close_fd_safe(&cfd);
      return false;
    }
  }

  /* Przywracamy tryb blokujący i ustawiamy SO_RCVTIMEO */
  fcntl(cfd, F_SETFL, flags);

  if (!configure_client_socket(cfd, s->cfg.recv_timeout_ms)) {
    close_fd_safe(&cfd);
    return false;
  }

  s->client_fd = cfd;
  TCP_LOGI("Connected to TCP server %s:%u", s->cfg.host, (unsigned)s->cfg.port);
  return true;
}

/* ====================================================================
 * 2. Implementacja interfejsu pipeline_src_ops_t
 * ==================================================================== */

static bool tcp_src_open(void *ctx) {
  struct asrc_tcp_s *s = (struct asrc_tcp_s *)ctx;
  if (!s || !s->initialized) {
    return false;
  }

  close_fd_safe(&s->client_fd);
  close_fd_safe(&s->listen_fd);
  s->align_len = 0;
  s->diag.is_open = false;
  s->diag.is_connected = false;

  bool ok = (s->cfg.mode == ASRC_TCP_MODE_SERVER) ? open_server_socket(s)
                                                  : open_client_socket(s);
  if (!ok) {
    s->diag.err_cnt++;
    return false;
  }

  s->diag.is_open = true;
  s->diag.is_connected = true;
  return true;
}

static bool tcp_src_read(void *ctx, void *dst, size_t max_bytes,
                         size_t *out_bytes, bool *eos) {
  struct asrc_tcp_s *s = (struct asrc_tcp_s *)ctx;
  if (!s || !dst || !out_bytes || !eos || s->client_fd < 0) {
    return false;
  }

  *out_bytes = 0;
  *eos = false;
  s->diag.recv_calls++;

  if (max_bytes == 0U) {
    return true;
  }

  uint8_t *out_ptr = (uint8_t *)dst;
  size_t total = 0;

  /* 1. Przepisujemy ewentualny ogon niepełnej ramki z poprzedniego pakietu */
  if (s->align_len > 0U) {
    size_t to_copy = (s->align_len <= max_bytes) ? s->align_len : max_bytes;
    memcpy(out_ptr, s->align_buf, to_copy);
    if (to_copy < s->align_len) {
      memmove(s->align_buf, s->align_buf + to_copy, s->align_len - to_copy);
    }
    s->align_len -= to_copy;
    total += to_copy;
  }

  /* 2. Odbiór nowej paczki z gniazda TCP */
  if (total < max_bytes) {
    ssize_t r = recv(s->client_fd, out_ptr + total, max_bytes - total, 0);
    if (r > 0) {
      total += (size_t)r;
      s->diag.rx_bytes += (uint64_t)r;
    } else if (r == 0) {
      /* Peer zamknął połączenie (FIN) */
      *eos = true;
      s->diag.is_connected = false;
    } else {
      int err = errno;
      if (err == EWOULDBLOCK || err == EAGAIN || err == EINTR) {
        s->diag.timeout_cnt++;
      } else {
        TCP_LOGE("recv() socket error: errno=%d", err);
        s->diag.err_cnt++;
        s->diag.is_connected = false;
        return false;
      }
    }
  }

  /* 3. Wyrównanie do granicy ramki PCM (jeśli skonfigurowano frame_align_bytes)
   */
  size_t align = s->cfg.frame_align_bytes;
  if (align > 1U && total > 0U) {
    size_t rem = total % align;
    if (rem > 0U) {
      if (*eos) {
        TCP_LOGW("Dropping %u trailing unaligned PCM bytes at EOS",
                 (unsigned)rem);
        total -= rem;
      } else if (s->align_len + rem <= sizeof(s->align_buf)) {
        memcpy(s->align_buf + s->align_len, out_ptr + (total - rem), rem);
        s->align_len += rem;
        total -= rem;
      }
    }
  }

  *out_bytes = total;
  return true;
}

static void tcp_src_close(void *ctx) {
  struct asrc_tcp_s *s = (struct asrc_tcp_s *)ctx;
  if (!s) {
    return;
  }
  close_fd_safe(&s->client_fd);
  close_fd_safe(&s->listen_fd);
  s->align_len = 0;
  s->diag.is_open = false;
  s->diag.is_connected = false;
}

static const pipeline_src_ops_t s_tcp_src_ops = {
    .open = tcp_src_open,
    .read = tcp_src_read,
    .close = tcp_src_close,
};

/* ====================================================================
 * 3. Publiczne API cyklu życia, konfiguracji i diagnostyki
 * ==================================================================== */

asrc_tcp_err_t asrc_tcp_init(asrc_tcp_handle_storage_t *storage,
                             const asrc_tcp_cfg_t *cfg, asrc_tcp_t *out) {
  if (!storage || !validate_cfg(cfg) || !out) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }

  memset(storage, 0, sizeof(*storage));
  struct asrc_tcp_s *s = (struct asrc_tcp_s *)storage;
  apply_cfg_with_defaults(&s->cfg, cfg);
  s->listen_fd = -1;
  s->client_fd = -1;
  s->align_len = 0;
  s->initialized = true;

  *out = s;
  return ASRC_TCP_OK;
}

asrc_tcp_err_t asrc_tcp_destroy(asrc_tcp_t src) {
  if (!src) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }
  tcp_src_close(src);
  memset(src, 0, sizeof(struct asrc_tcp_s));
  src->listen_fd = -1;
  src->client_fd = -1;
  return ASRC_TCP_OK;
}

asrc_tcp_err_t asrc_tcp_reconfig(asrc_tcp_t src, const asrc_tcp_cfg_t *cfg) {
  if (!src || !src->initialized || !validate_cfg(cfg)) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }
  if (src->diag.is_open) {
    return ASRC_TCP_ERR_STATE;
  }
  apply_cfg_with_defaults(&src->cfg, cfg);
  src->align_len = 0;
  return ASRC_TCP_OK;
}

const pipeline_src_ops_t *asrc_tcp_get_ops(void) { return &s_tcp_src_ops; }

asrc_tcp_err_t asrc_tcp_fill_compressed_cfg(asrc_tcp_t src, const char *name,
                                            adec_codec_t codec,
                                            pipeline_src_cfg_t *out_src_cfg) {
  if (!src || !src->initialized || !out_src_cfg) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }
  memset(out_src_cfg, 0, sizeof(*out_src_cfg));
  out_src_cfg->name = name ? name : "tcp_stream";
  out_src_cfg->ops = &s_tcp_src_ops;
  out_src_cfg->ctx = src;
  out_src_cfg->is_raw_pcm = false;
  out_src_cfg->codec = codec;
  return ASRC_TCP_OK;
}

asrc_tcp_err_t asrc_tcp_fill_raw_pcm_cfg(asrc_tcp_t src, const char *name,
                                         const ai2s_audio_cfg_t *pcm_cfg,
                                         pipeline_src_cfg_t *out_src_cfg) {
  if (!src || !src->initialized || !pcm_cfg || !out_src_cfg) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }
  if (pcm_cfg->rate == 0U || pcm_cfg->frame_size == 0U) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }
  memset(out_src_cfg, 0, sizeof(*out_src_cfg));
  out_src_cfg->name = name ? name : "tcp_raw_pcm";
  out_src_cfg->ops = &s_tcp_src_ops;
  out_src_cfg->ctx = src;
  out_src_cfg->is_raw_pcm = true;
  out_src_cfg->pcm_cfg = *pcm_cfg;
  return ASRC_TCP_OK;
}

asrc_tcp_diag_t asrc_tcp_get_diag(asrc_tcp_t src) {
  asrc_tcp_diag_t empty = {0};
  if (!src) {
    return empty;
  }
  return src->diag;
}

asrc_tcp_err_t asrc_tcp_reset_diag(asrc_tcp_t src) {
  if (!src) {
    return ASRC_TCP_ERR_INVALID_ARG;
  }
  bool was_open = src->diag.is_open;
  bool was_conn = src->diag.is_connected;
  memset(&src->diag, 0, sizeof(src->diag));
  src->diag.is_open = was_open;
  src->diag.is_connected = was_conn;
  return ASRC_TCP_OK;
}
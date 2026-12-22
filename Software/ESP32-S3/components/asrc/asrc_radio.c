/**
 * @file asrc_radio.c
 * @brief Implementacja klienta radia internetowego HTTP / ICY na surowych
 *        gniazdach lwIP (w stylu asrc_tcp.c, zero malloc).
 *
 * @note Obsługuje:
 *       - HTTP/1.0, HTTP/1.1, HTTPS (esp_tls + esp_crt_bundle) oraz odpowiedzi
 *         SHOUTcast "ICY 200 OK",
 *       - DNS (getaddrinfo), nieblokujący connect() z poll_step_ms i abort(),
 *       - przekierowania 301/302/303/307/308 (absolutne, względne, http<->https),
 *       - dekodowanie Transfer-Encoding: chunked,
 *       - wycinanie bloków icy-metaint oraz parsowanie StreamTitle / icy-name.
 */

#include "asrc_radio.h"

#include <ctype.h>
#include <errno.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <fcntl.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <unistd.h>

#define ASRC_RADIO_CTX_MAGIC 0x52414431UL /* "RAD1" */
#define ASRC_RADIO_LINE_BUF_BYTES 512U
#define ASRC_RADIO_META_BUF_BYTES 256U
#define ASRC_RADIO_RX_BUF_BYTES 1024U
#define ASRC_RADIO_REQ_BUF_BYTES 512U

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

typedef enum {
  CHUNK_STATE_SIZE = 0,
  CHUNK_STATE_DATA,
  CHUNK_STATE_TRAILER_CRLF,
  CHUNK_STATE_DONE,
} radio_chunk_state_t;

struct asrc_radio_ctx {
  uint32_t magic;
  asrc_radio_cfg_t cfg;
  asrc_radio_diag_t diag;
  asrc_radio_info_t info;

  char url[ASRC_RADIO_MAX_URL_LEN];
  char cur_url[ASRC_RADIO_MAX_URL_LEN];
  char host[ASRC_RADIO_MAX_HOST_LEN];
  char path[ASRC_RADIO_MAX_PATH_LEN];
  uint16_t port;
  bool is_tls;

  int sock_fd;
  esp_tls_t *tls;
  bool is_open;
  bool eof_reached;
  _Atomic bool abort_req;

  /* Bufor wyprzedzenia używany przy nagłówkach HTTP/chunk i resztkach po \r\n */
  uint8_t rx_buf[ASRC_RADIO_RX_BUF_BYTES];
  size_t rx_pos;
  size_t rx_len;

  /* Bufory robocze nagłówków oraz bloków metadanych ICY */
  char line_buf[ASRC_RADIO_LINE_BUF_BYTES];
  char meta_buf[ASRC_RADIO_META_BUF_BYTES];
  asrc_radio_meta_t last_meta;

  /* Stan dekodera Transfer-Encoding: chunked */
  radio_chunk_state_t chunk_state;
  uint32_t chunk_rem;

  /* Stan demuxera icy-metaint */
  uint32_t icy_audio_rem;
};

_Static_assert(sizeof(struct asrc_radio_ctx) <=
                   sizeof(asrc_radio_handle_storage_t),
               "asrc_radio_handle_storage_t is smaller than struct asrc_radio_ctx");

/* ====================================================================
 * 1. Funkcje pomocnicze (stringi, URL, nagłówki, gniazdo)
 * ==================================================================== */

static inline bool is_valid_ctx(const struct asrc_radio_ctx *s) {
  return (s != NULL && s->magic == ASRC_RADIO_CTX_MAGIC);
}

static void copy_str_bounded(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0U) {
    return;
  }
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strnlen(src, cap - 1U);
  if (len > 0U) {
    memcpy(dst, src, len);
  }
  dst[len] = '\0';
}

static char *trim_ws(char *s) {
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
    s++;
  }
  size_t len = strlen(s);
  while (len > 0U && (s[len - 1U] == ' ' || s[len - 1U] == '\t' ||
                      s[len - 1U] == '\r' || s[len - 1U] == '\n')) {
    s[--len] = '\0';
  }
  return s;
}

static int ci_cmp_prefix(const char *s, const char *prefix) {
  while (*prefix) {
    if (*s == '\0') {
      return -1;
    }
    int c1 = tolower((unsigned char)*s);
    int c2 = tolower((unsigned char)*prefix);
    if (c1 != c2) {
      return c1 - c2;
    }
    s++;
    prefix++;
  }
  return 0;
}

static bool ci_contains(const char *haystack, const char *needle) {
  size_t nlen = strlen(needle);
  if (nlen == 0U) {
    return true;
  }
  for (const char *p = haystack; *p != '\0'; p++) {
    if (ci_cmp_prefix(p, needle) == 0) {
      return true;
    }
  }
  return false;
}

static void close_socket_fd(struct asrc_radio_ctx *s) {
  if (s->tls) {
    esp_tls_conn_destroy(s->tls);
    s->tls = NULL;
  }
  if (s->sock_fd >= 0) {
    (void)shutdown(s->sock_fd, SHUT_RDWR);
    close(s->sock_fd);
    s->sock_fd = -1;
  }
  s->is_open = false;
  s->eof_reached = false;
  s->rx_pos = 0U;
  s->rx_len = 0U;
  s->chunk_state = CHUNK_STATE_SIZE;
  s->chunk_rem = 0U;
  s->icy_audio_rem = 0U;
  s->diag.is_connected = false;
}

static asrc_radio_err_t parse_stream_url(const char *url, bool *is_tls_out,
                                         char *host_out, size_t host_cap,
                                         uint16_t *port_out, char *path_out,
                                         size_t path_cap) {
  if (!url || url[0] == '\0' || !is_tls_out) {
    return ASRC_RADIO_ERR_ARG;
  }

  bool is_tls = false;
  const char *p = NULL;
  if (ci_cmp_prefix(url, "https://") == 0) {
    is_tls = true;
    p = url + 8;
  } else if (ci_cmp_prefix(url, "http://") == 0) {
    is_tls = false;
    p = url + 7;
  } else {
    return ASRC_RADIO_ERR_ARG;
  }
  *is_tls_out = is_tls;

  const char *end = p + strlen(p);

  /* Odetnij fragment '#...' */
  const char *hash = strchr(p, '#');
  if (hash && hash < end) {
    end = hash;
  }

  const char *slash = memchr(p, '/', (size_t)(end - p));
  const char *auth_end = slash ? slash : end;

  if (auth_end == p) {
    return ASRC_RADIO_ERR_ARG;
  }

  /* Opcjonalny port ":NNN" */
  const char *colon = memchr(p, ':', (size_t)(auth_end - p));
  const char *host_end = colon ? colon : auth_end;
  size_t host_len = (size_t)(host_end - p);
  if (host_len == 0U || host_len >= host_cap) {
    return ASRC_RADIO_ERR_ARG;
  }
  memcpy(host_out, p, host_len);
  host_out[host_len] = '\0';

  uint16_t port = is_tls ? 443U : 80U;
  if (colon) {
    const char *pp = colon + 1;
    if (pp >= auth_end) {
      return ASRC_RADIO_ERR_ARG;
    }
    uint32_t pval = 0U;
    while (pp < auth_end) {
      if (*pp < '0' || *pp > '9') {
        return ASRC_RADIO_ERR_ARG;
      }
      pval = pval * 10U + (uint32_t)(*pp - '0');
      if (pval > 65535U) {
        return ASRC_RADIO_ERR_ARG;
      }
      pp++;
    }
    if (pval == 0U) {
      return ASRC_RADIO_ERR_ARG;
    }
    port = (uint16_t)pval;
  }
  *port_out = port;

  if (slash) {
    size_t path_len = (size_t)(end - slash);
    if (path_len >= path_cap) {
      return ASRC_RADIO_ERR_ARG;
    }
    memcpy(path_out, slash, path_len);
    path_out[path_len] = '\0';
  } else {
    copy_str_bounded(path_out, path_cap, "/");
  }

  return ASRC_RADIO_OK;
}

static bool resolve_redirect_url(const struct asrc_radio_ctx *s,
                                 const char *location, char *out_url,
                                 size_t out_cap) {
  if (!location || location[0] == '\0') {
    return false;
  }

  if (ci_cmp_prefix(location, "http://") == 0 ||
      ci_cmp_prefix(location, "https://") == 0) {
    if (strlen(location) >= out_cap) {
      return false;
    }
    copy_str_bounded(out_url, out_cap, location);
    return true;
  }

  const char *scheme = s->is_tls ? "https" : "http";
  uint16_t default_port = s->is_tls ? 443U : 80U;

  if (location[0] == '/' && location[1] == '/') {
    int n = snprintf(out_url, out_cap, "%s:%s", scheme, location);
    return (n > 0 && (size_t)n < out_cap);
  }

  if (location[0] == '/') {
    int n = (s->port == default_port)
                ? snprintf(out_url, out_cap, "%s://%s%s", scheme, s->host,
                           location)
                : snprintf(out_url, out_cap, "%s://%s:%u%s", scheme, s->host,
                           (unsigned)s->port, location);
    return (n > 0 && (size_t)n < out_cap);
  }

  /* Ścieżka względna względem bieżącego katalogu */
  const char *last_slash = strrchr(s->path, '/');
  size_t dir_len = last_slash ? (size_t)(last_slash - s->path + 1) : 1U;
  int n = (s->port == default_port)
              ? snprintf(out_url, out_cap, "%s://%s%.*s%s", scheme, s->host,
                         (int)dir_len, s->path, location)
              : snprintf(out_url, out_cap, "%s://%s:%u%.*s%s", scheme, s->host,
                         (unsigned)s->port, (int)dir_len, s->path, location);
  return (n > 0 && (size_t)n < out_cap);
}

static asrc_radio_codec_t parse_content_type(const char *ct) {
  if (ci_contains(ct, "aacp") || ci_contains(ct, "audio/aac") ||
      ci_contains(ct, "audio/x-aac") || ci_contains(ct, "audio/mp4")) {
    return ASRC_RADIO_CODEC_AAC;
  }
  if (ci_contains(ct, "audio/mpeg") || ci_contains(ct, "audio/mp3") ||
      ci_contains(ct, "audio/x-mpeg")) {
    return ASRC_RADIO_CODEC_MP3;
  }
  return ASRC_RADIO_CODEC_UNKNOWN;
}

static bool is_non_audio_content_type(const char *ct) {
  return ci_cmp_prefix(ct, "text/") == 0 ||
         ci_cmp_prefix(ct, "image/") == 0 ||
         ci_cmp_prefix(ct, "video/") == 0 ||
         ci_contains(ct, "application/json") ||
         ci_contains(ct, "application/xml") ||
         ci_contains(ct, "application/xhtml");
}

/* ====================================================================
 * 2. Operacje gniazdowe (non-blocking connect, send, recv z timeout/abort)
 * ==================================================================== */

static bool connect_with_timeout(struct asrc_radio_ctx *s) {
  char port_str[8];
  (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned)s->port);

  struct addrinfo hints = {
      .ai_family = AF_INET,
      .ai_socktype = SOCK_STREAM,
  };
  struct addrinfo *res = NULL;
  int gai = getaddrinfo(s->host, port_str, &hints, &res);
  if (gai != 0 || res == NULL) {
    ASRC_LOGE("DNS lookup failed for '%s': err=%d", s->host, gai);
    s->diag.sock_err_cnt++;
    return false;
  }

  int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    freeaddrinfo(res);
    s->diag.sock_err_cnt++;
    return false;
  }

  int nodelay = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  int keepalive = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));

  int rcvbuf = (int)ASRC_RADIO_SO_RCVBUF_BYTES;
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

  int flags = fcntl(fd, F_GETFL, 0);
  (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(fd, res->ai_addr, res->ai_addrlen);
  freeaddrinfo(res);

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
        ASRC_LOGE("connect timeout to %s:%u", s->host, (unsigned)s->port);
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
        ASRC_LOGE("connect failed to %s:%u (so_err=%d)", s->host,
                  (unsigned)s->port, so_err);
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
  s->diag.is_connected = true;
  return true;
}

static void tls_wait_step(struct asrc_radio_ctx *s, bool want_write) {
  int fd = -1;
  if (s->tls && esp_tls_get_conn_sockfd(s->tls, &fd) == ESP_OK && fd >= 0) {
    int step_ms = (int)s->cfg.poll_step_ms;
    if (step_ms < (int)portTICK_PERIOD_MS) {
      step_ms = (int)portTICK_PERIOD_MS;
    }
    struct pollfd pfd = {
        .fd = fd,
        .events = want_write ? POLLOUT : POLLIN,
        .revents = 0,
    };
    (void)poll(&pfd, 1, step_ms);
  } else {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

static bool connect_tls_with_timeout(struct asrc_radio_ctx *s) {
  esp_tls_t *tls = esp_tls_init();
  if (!tls) {
    s->diag.sock_err_cnt++;
    ASRC_LOGE("esp_tls_init failed");
    return false;
  }

  esp_tls_cfg_t tls_cfg = {
      .crt_bundle_attach = esp_crt_bundle_attach,
      .timeout_ms = (int)s->cfg.connect_timeout_ms,
      .non_block = true,
  };

  int64_t t0_us = esp_timer_get_time();
  int64_t deadline_us =
      t0_us + ((int64_t)s->cfg.connect_timeout_ms * 1000LL);

  while (true) {
    if (atomic_load(&s->abort_req)) {
      esp_tls_conn_destroy(tls);
      return false;
    }
    if (esp_timer_get_time() >= deadline_us) {
      esp_tls_conn_destroy(tls);
      s->diag.timeout_cnt++;
      ASRC_LOGE("TLS connect timeout to %s:%u after %ld ms", s->host,
                (unsigned)s->port,
                (long)((esp_timer_get_time() - t0_us) / 1000LL));
      return false;
    }

    int rc = esp_tls_conn_new_async(s->host, (int)strlen(s->host),
                                    (int)s->port, &tls_cfg, tls);
    if (rc == 1) {
      int fd = -1;
      if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
        int rcvbuf = (int)ASRC_RADIO_SO_RCVBUF_BYTES;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
      }
      ASRC_LOGI("TLS connected to %s:%u in %ld ms", s->host, (unsigned)s->port,
                (long)((esp_timer_get_time() - t0_us) / 1000LL));
      s->tls = tls;
      s->diag.is_connected = true;
      return true;
    }
    if (rc < 0) {
      ASRC_LOGE("TLS connect failed to %s:%u (rc=%d)", s->host,
                (unsigned)s->port, rc);
      esp_tls_conn_destroy(tls);
      s->diag.sock_err_cnt++;
      return false;
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

static bool connect_transport(struct asrc_radio_ctx *s) {
  return s->is_tls ? connect_tls_with_timeout(s) : connect_with_timeout(s);
}

static bool send_all(struct asrc_radio_ctx *s, const char *buf, size_t len) {
  size_t sent = 0U;
  int64_t deadline_us =
      esp_timer_get_time() + ((int64_t)s->cfg.read_timeout_ms * 1000LL);

  while (sent < len) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }
    if (esp_timer_get_time() >= deadline_us) {
      s->diag.timeout_cnt++;
      return false;
    }
    ssize_t n;
    if (s->is_tls) {
      n = esp_tls_conn_write(s->tls, buf + sent, len - sent);
      if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
        tls_wait_step(s, n == ESP_TLS_ERR_SSL_WANT_WRITE);
        continue;
      }
      if (n < 0) {
        s->diag.sock_err_cnt++;
        return false;
      }
    } else {
      n = send(s->sock_fd, buf + sent, len - sent, 0);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        s->diag.sock_err_cnt++;
        return false;
      }
    }
    if (n == 0) {
      s->diag.sock_err_cnt++;
      return false;
    }
    sent += (size_t)n;
    s->diag.tx_bytes += (uint64_t)n;
  }
  return true;
}

/* Odbiera bezpośrednio do dst (czeka na >= 1 B z krokowym poll/abort).
 * Zwraca true + *out_got == 0 oraz *out_eos = true przy czystym EOF. */
static bool sock_recv_some(struct asrc_radio_ctx *s, uint8_t *dst,
                           size_t max_len, size_t *out_got, bool *out_eos) {
  *out_got = 0U;
  *out_eos = false;

  if (max_len == 0U) {
    return true;
  }

  /* Najpierw opróżnij bufor wyprzedzenia z fazy nagłówków */
  if (s->rx_pos < s->rx_len) {
    size_t avail = s->rx_len - s->rx_pos;
    size_t take = MIN(avail, max_len);
    memcpy(dst, s->rx_buf + s->rx_pos, take);
    s->rx_pos += take;
    if (s->rx_pos >= s->rx_len) {
      s->rx_pos = 0U;
      s->rx_len = 0U;
    }
    *out_got = take;
    return true;
  }

  int64_t deadline_us =
      esp_timer_get_time() + ((int64_t)s->cfg.read_timeout_ms * 1000LL);

  while (true) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }
    if (esp_timer_get_time() >= deadline_us) {
      s->diag.timeout_cnt++;
      ASRC_LOGE("radio recv timeout");
      return false;
    }

    ssize_t n;
    if (s->is_tls) {
      n = esp_tls_conn_read(s->tls, (char *)dst, max_len);
      if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
        tls_wait_step(s, n == ESP_TLS_ERR_SSL_WANT_WRITE);
        continue;
      }
      if (n < 0) {
        s->diag.sock_err_cnt++;
        ASRC_LOGE("radio TLS recv error=%d", (int)n);
        return false;
      }
    } else {
      n = recv(s->sock_fd, dst, max_len, 0);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        s->diag.sock_err_cnt++;
        ASRC_LOGE("radio recv error errno=%d", errno);
        return false;
      }
    }
    if (n == 0) {
      *out_eos = true;
      return true;
    }
    *out_got = (size_t)n;
    s->diag.rx_bytes += (uint64_t)n;
    return true;
  }
}

static bool sock_read_byte(struct asrc_radio_ctx *s, uint8_t *out_b,
                           bool *out_eos) {
  *out_eos = false;
  if (s->rx_pos >= s->rx_len) {
    s->rx_pos = 0U;
    s->rx_len = 0U;
    size_t got = 0U;
    bool eos = false;
    if (!sock_recv_some(s, s->rx_buf, sizeof(s->rx_buf), &got, &eos)) {
      return false;
    }
    if (eos || got == 0U) {
      *out_eos = true;
      return true;
    }
    s->rx_len = got;
  }
  *out_b = s->rx_buf[s->rx_pos++];
  return true;
}

/* Czyta jedną linię zakończoną '\n' (ucina '\r\n'). Dłuższe linie przycina do
 * dst_cap - 1, ale konsumuje cały wiersz aż do '\n'. */
static bool sock_read_line(struct asrc_radio_ctx *s, char *dst, size_t dst_cap,
                           bool *out_eos) {
  *out_eos = false;
  size_t pos = 0U;

  while (true) {
    uint8_t b = 0U;
    bool eos = false;
    if (!sock_read_byte(s, &b, &eos)) {
      return false;
    }
    if (eos) {
      if (pos == 0U) {
        *out_eos = true;
      }
      dst[pos] = '\0';
      return true;
    }
    if (b == '\n') {
      if (pos > 0U && dst[pos - 1U] == '\r') {
        pos--;
      }
      dst[pos] = '\0';
      return true;
    }
    if (pos + 1U < dst_cap) {
      dst[pos++] = (char)b;
    }
  }
}

/* ====================================================================
 * 3. Transport HTTP (surowy strumień vs Transfer-Encoding: chunked)
 * ==================================================================== */

static bool transport_read(struct asrc_radio_ctx *s, uint8_t *dst,
                           size_t max_len, size_t *out_got, bool *out_eos) {
  *out_got = 0U;
  *out_eos = false;

  if (!s->info.chunked) {
    return sock_recv_some(s, dst, max_len, out_got, out_eos);
  }

  while (true) {
    if (s->chunk_state == CHUNK_STATE_DONE) {
      *out_eos = true;
      return true;
    }

    if (s->chunk_state == CHUNK_STATE_SIZE) {
      bool eos = false;
      if (!sock_read_line(s, s->line_buf, sizeof(s->line_buf), &eos)) {
        return false;
      }
      if (eos) {
        s->chunk_state = CHUNK_STATE_DONE;
        *out_eos = true;
        return true;
      }
      char *p = trim_ws(s->line_buf);
      if (*p == '\0') {
        continue;
      }
      char *endptr = NULL;
      unsigned long csz = strtoul(p, &endptr, 16);
      if (endptr == p) {
        s->diag.proto_err_cnt++;
        ASRC_LOGE("Invalid HTTP chunk size: '%s'", p);
        return false;
      }
      if (csz == 0UL) {
        s->chunk_state = CHUNK_STATE_DONE;
        *out_eos = true;
        return true;
      }
      s->chunk_rem = (uint32_t)csz;
      s->chunk_state = CHUNK_STATE_DATA;
    }

    if (s->chunk_state == CHUNK_STATE_DATA) {
      size_t want = MIN(max_len, (size_t)s->chunk_rem);
      size_t got = 0U;
      bool eos = false;
      if (!sock_recv_some(s, dst, want, &got, &eos)) {
        return false;
      }
      if (eos) {
        s->chunk_state = CHUNK_STATE_DONE;
        *out_eos = true;
        return true;
      }
      s->chunk_rem -= (uint32_t)got;
      if (s->chunk_rem == 0U) {
        s->chunk_state = CHUNK_STATE_TRAILER_CRLF;
      }
      *out_got = got;
      return true;
    }

    if (s->chunk_state == CHUNK_STATE_TRAILER_CRLF) {
      bool eos = false;
      if (!sock_read_line(s, s->line_buf, sizeof(s->line_buf), &eos)) {
        return false;
      }
      if (eos) {
        s->chunk_state = CHUNK_STATE_DONE;
        *out_eos = true;
        return true;
      }
      s->chunk_state = CHUNK_STATE_SIZE;
    }
  }
}

static bool transport_read_exact(struct asrc_radio_ctx *s, uint8_t *dst,
                                 size_t len, bool *out_eos) {
  *out_eos = false;
  size_t total = 0U;
  while (total < len) {
    size_t got = 0U;
    bool eos = false;
    if (!transport_read(s, dst + total, len - total, &got, &eos)) {
      return false;
    }
    if (eos) {
      *out_eos = true;
      return true;
    }
    total += got;
  }
  return true;
}

/* ====================================================================
 * 4. Metadane ICY (wycinanie icy-metaint + parsowanie StreamTitle)
 * ==================================================================== */

static void emit_meta_if_changed(struct asrc_radio_ctx *s,
                                 const asrc_radio_meta_t *meta) {
  if (!meta || meta->mask == 0U) {
    return;
  }
  if (meta->mask == s->last_meta.mask &&
      strncmp(meta->title, s->last_meta.title, sizeof(meta->title)) == 0 &&
      strncmp(meta->artist, s->last_meta.artist, sizeof(meta->artist)) == 0) {
    return;
  }
  s->last_meta = *meta;
  s->diag.meta_events++;
  if (s->cfg.on_meta) {
    s->cfg.on_meta(s->cfg.user_ctx, meta);
  }
}

static void parse_icy_meta_block(struct asrc_radio_ctx *s, const char *raw,
                                 size_t raw_len) {
  /* Szukamy StreamTitle='...'; (case-insensitive) */
  const char *key = NULL;
  for (size_t i = 0; i < raw_len; i++) {
    if (ci_cmp_prefix(raw + i, "StreamTitle='") == 0) {
      key = raw + i + 13;
      break;
    }
  }
  if (!key) {
    return;
  }

  const char *raw_end = raw + raw_len;
  const char *val_end = raw_end;
  for (const char *p = key; p < raw_end; p++) {
    if (*p == '\'' && ((p + 1 == raw_end) || p[1] == ';')) {
      val_end = p;
      break;
    }
  }

  size_t val_len = (size_t)(val_end - key);
  if (val_len == 0U) {
    return;
  }

  char full[128];
  size_t copy_len = MIN(val_len, sizeof(full) - 1U);
  memcpy(full, key, copy_len);
  full[copy_len] = '\0';

  asrc_radio_meta_t meta = {0};
  const char *sep = strstr(full, " - ");
  if (sep) {
    size_t artist_len = (size_t)(sep - full);
    size_t a_copy = MIN(artist_len, sizeof(meta.artist) - 1U);
    memcpy(meta.artist, full, a_copy);
    meta.artist[a_copy] = '\0';
    copy_str_bounded(meta.title, sizeof(meta.title), sep + 3);
    meta.mask = ASRC_RADIO_META_ARTIST_SET | ASRC_RADIO_META_TITLE_SET;
  } else {
    copy_str_bounded(meta.title, sizeof(meta.title), full);
    meta.artist[0] = '\0';
    meta.mask = ASRC_RADIO_META_TITLE_SET | ASRC_RADIO_META_ARTIST_SET;
  }

  emit_meta_if_changed(s, &meta);
}

static bool consume_icy_metadata(struct asrc_radio_ctx *s, bool *out_eos) {
  *out_eos = false;
  uint8_t len_byte = 0U;
  bool eos = false;
  if (!transport_read_exact(s, &len_byte, 1U, &eos)) {
    return false;
  }
  if (eos) {
    *out_eos = true;
    return true;
  }

  size_t meta_bytes = (size_t)len_byte * 16U;
  if (meta_bytes == 0U) {
    s->icy_audio_rem = s->info.icy_metaint;
    return true;
  }

  size_t saved = 0U;
  size_t remaining = meta_bytes;
  uint8_t discard[64];

  while (remaining > 0U) {
    size_t got = 0U;
    uint8_t *dst = NULL;
    size_t want = 0U;

    if (saved + 1U < sizeof(s->meta_buf)) {
      dst = (uint8_t *)s->meta_buf + saved;
      want = MIN(remaining, sizeof(s->meta_buf) - 1U - saved);
    } else {
      dst = discard;
      want = MIN(remaining, sizeof(discard));
    }

    if (!transport_read(s, dst, want, &got, &eos)) {
      return false;
    }
    if (eos) {
      *out_eos = true;
      return true;
    }
    if (dst != discard) {
      saved += got;
    }
    remaining -= got;
  }

  s->meta_buf[saved] = '\0';
  parse_icy_meta_block(s, s->meta_buf, saved);
  s->icy_audio_rem = s->info.icy_metaint;
  return true;
}

/* ====================================================================
 * 5. Handshake HTTP/ICY (wysyłka GET, nagłówki, redirecty)
 * ==================================================================== */

static asrc_radio_err_t send_http_get(struct asrc_radio_ctx *s) {
  char req[ASRC_RADIO_REQ_BUF_BYTES];
  uint16_t default_port = s->is_tls ? 443U : 80U;
  int n = (s->port == default_port)
              ? snprintf(req, sizeof(req),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s\r\n"
                         "User-Agent: SymphonyESP/1.0\r\n"
                         "Icy-MetaData: 1\r\n"
                         "Accept: */*\r\n"
                         "Connection: close\r\n"
                         "\r\n",
                         s->path, s->host)
              : snprintf(req, sizeof(req),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s:%u\r\n"
                         "User-Agent: SymphonyESP/1.0\r\n"
                         "Icy-MetaData: 1\r\n"
                         "Accept: */*\r\n"
                         "Connection: close\r\n"
                         "\r\n",
                         s->path, s->host, (unsigned)s->port);
  if (n <= 0 || (size_t)n >= sizeof(req)) {
    return ASRC_RADIO_ERR_ARG;
  }
  return send_all(s, req, (size_t)n) ? ASRC_RADIO_OK : ASRC_RADIO_ERR_NET;
}

static int parse_status_code(const char *status_line) {
  if (ci_cmp_prefix(status_line, "ICY ") == 0) {
    return atoi(status_line + 4);
  }
  if (ci_cmp_prefix(status_line, "HTTP/") == 0) {
    const char *sp = strchr(status_line, ' ');
    if (sp) {
      return atoi(sp + 1);
    }
  }
  return -1;
}

static bool radio_open_impl(void *ctx) {
  struct asrc_radio_ctx *s = (struct asrc_radio_ctx *)ctx;
  if (!is_valid_ctx(s) || s->url[0] == '\0') {
    return false;
  }

  close_socket_fd(s);
  memset(&s->info, 0, sizeof(s->info));
  memset(&s->last_meta, 0, sizeof(s->last_meta));
  copy_str_bounded(s->cur_url, sizeof(s->cur_url), s->url);

  uint8_t max_hops = s->cfg.max_redirects ? s->cfg.max_redirects
                                          : ASRC_RADIO_DEFAULT_MAX_REDIRECTS;

  for (uint8_t hop = 0U; hop <= max_hops; hop++) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }

    asrc_radio_err_t uerr =
        parse_stream_url(s->cur_url, &s->is_tls, s->host, sizeof(s->host),
                         &s->port, s->path, sizeof(s->path));
    if (uerr != ASRC_RADIO_OK) {
      s->diag.proto_err_cnt++;
      return false;
    }

    ASRC_LOGI("Connecting radio: %s://%s:%u%s", s->is_tls ? "https" : "http",
              s->host, (unsigned)s->port, s->path);
    if (!connect_transport(s)) {
      return false;
    }

    if (send_http_get(s) != ASRC_RADIO_OK) {
      close_socket_fd(s);
      return false;
    }

    /* Linia statusu */
    bool eos = false;
    if (!sock_read_line(s, s->line_buf, sizeof(s->line_buf), &eos) || eos) {
      close_socket_fd(s);
      s->diag.proto_err_cnt++;
      return false;
    }

    int status_code = parse_status_code(s->line_buf);
    if (status_code < 0) {
      ASRC_LOGE("Invalid HTTP/ICY status line: '%s'", s->line_buf);
      close_socket_fd(s);
      s->diag.proto_err_cnt++;
      return false;
    }

    /* Nagłówki */
    memset(&s->info, 0, sizeof(s->info));
    char location[ASRC_RADIO_MAX_URL_LEN];
    char content_type[64];
    location[0] = '\0';
    content_type[0] = '\0';

    while (true) {
      if (!sock_read_line(s, s->line_buf, sizeof(s->line_buf), &eos)) {
        close_socket_fd(s);
        return false;
      }
      if (eos) {
        close_socket_fd(s);
        s->diag.proto_err_cnt++;
        return false;
      }
      if (s->line_buf[0] == '\0') {
        break; /* Koniec nagłówków HTTP */
      }

      char *colon = strchr(s->line_buf, ':');
      if (!colon) {
        continue;
      }
      *colon = '\0';
      char *name = trim_ws(s->line_buf);
      char *val = trim_ws(colon + 1);

      if (ci_cmp_prefix(name, "content-type") == 0 && name[12] == '\0') {
        copy_str_bounded(content_type, sizeof(content_type), val);
        s->info.codec = parse_content_type(val);
      } else if (ci_cmp_prefix(name, "location") == 0 && name[8] == '\0') {
        copy_str_bounded(location, sizeof(location), val);
      } else if (ci_cmp_prefix(name, "transfer-encoding") == 0 &&
                 name[17] == '\0') {
        if (ci_contains(val, "chunked")) {
          s->info.chunked = true;
        }
      } else if (ci_cmp_prefix(name, "icy-metaint") == 0 && name[11] == '\0') {
        unsigned long mi = strtoul(val, NULL, 10);
        s->info.icy_metaint = (uint32_t)mi;
      } else if (ci_cmp_prefix(name, "icy-br") == 0 && name[6] == '\0') {
        s->info.bitrate_kbps = (uint32_t)strtoul(val, NULL, 10);
      } else if (ci_cmp_prefix(name, "icy-sr") == 0 && name[6] == '\0') {
        s->info.sample_rate_hint = (uint32_t)strtoul(val, NULL, 10);
      } else if (ci_cmp_prefix(name, "icy-name") == 0 && name[8] == '\0') {
        copy_str_bounded(s->info.station_name, sizeof(s->info.station_name),
                         val);
      }
    }

    /* Przekierowania HTTP 3xx */
    if (status_code == 301 || status_code == 302 || status_code == 303 ||
        status_code == 307 || status_code == 308) {
      char next_url[ASRC_RADIO_MAX_URL_LEN];
      if (!resolve_redirect_url(s, location, next_url, sizeof(next_url))) {
        ASRC_LOGE("Redirect %d without valid Location header", status_code);
        close_socket_fd(s);
        s->diag.proto_err_cnt++;
        return false;
      }
      ASRC_LOGI("Radio redirect %d -> %s", status_code, next_url);
      close_socket_fd(s);
      s->diag.redirect_cnt++;
      copy_str_bounded(s->cur_url, sizeof(s->cur_url), next_url);
      continue;
    }

    if (status_code < 200 || status_code >= 300) {
      ASRC_LOGE("Radio HTTP error status=%d", status_code);
      close_socket_fd(s);
      s->diag.proto_err_cnt++;
      return false;
    }

    if (content_type[0] != '\0' && is_non_audio_content_type(content_type)) {
      ASRC_LOGE("Non-audio Content-Type: '%s' (expected audio stream URL)",
                content_type);
      close_socket_fd(s);
      s->diag.proto_err_cnt++;
      return false;
    }

    s->icy_audio_rem = s->info.icy_metaint;
    s->chunk_state = CHUNK_STATE_SIZE;
    s->chunk_rem = 0U;
    s->eof_reached = false;
    s->is_open = true;

    ASRC_LOGI("Radio connected: codec=%d metaint=%lu chunked=%d br=%lu "
              "station='%s'",
              (int)s->info.codec, (unsigned long)s->info.icy_metaint,
              (int)s->info.chunked, (unsigned long)s->info.bitrate_kbps,
              s->info.station_name);

    if (s->info.station_name[0] != '\0') {
      asrc_radio_meta_t init_meta = {0};
      copy_str_bounded(init_meta.title, sizeof(init_meta.title),
                       s->info.station_name);
      init_meta.mask = ASRC_RADIO_META_TITLE_SET;
      emit_meta_if_changed(s, &init_meta);
    }

    return true;
  }

  ASRC_LOGE("Too many radio redirects (> %u)", (unsigned)max_hops);
  s->diag.proto_err_cnt++;
  return false;
}

static bool radio_read_impl(void *ctx, void *dst, size_t max_len,
                            size_t *out_got, bool *out_eos) {
  struct asrc_radio_ctx *s = (struct asrc_radio_ctx *)ctx;
  if (!is_valid_ctx(s) || !dst || !out_got || !out_eos) {
    return false;
  }

  *out_got = 0U;
  *out_eos = false;

  if (!s->is_open) {
    return false;
  }
  if (s->eof_reached) {
    *out_eos = true;
    return true;
  }
  if (max_len == 0U) {
    return true;
  }

  /* Pętla pozwala zwrócić bajty audio nawet jeśli dokładnie na początku
   * trafiliśmy na blok metadanych ICY. */
  while (true) {
    if (atomic_load(&s->abort_req)) {
      return false;
    }

    if (s->info.icy_metaint > 0U && s->icy_audio_rem == 0U) {
      bool eos = false;
      if (!consume_icy_metadata(s, &eos)) {
        return false;
      }
      if (eos) {
        s->eof_reached = true;
        *out_eos = true;
        return true;
      }
      continue;
    }

    size_t want = max_len;
    if (s->info.icy_metaint > 0U) {
      want = MIN(want, (size_t)s->icy_audio_rem);
    }

    size_t got = 0U;
    bool eos = false;
    if (!transport_read(s, (uint8_t *)dst, want, &got, &eos)) {
      return false;
    }

    if (s->info.icy_metaint > 0U && got > 0U) {
      s->icy_audio_rem -= (uint32_t)got;
    }

    if (got > 0U) {
      s->diag.audio_bytes += (uint64_t)got;
      *out_got = got;
    }
    if (eos) {
      s->eof_reached = true;
      *out_eos = true;
    }
    return true;
  }
}

static void radio_close_impl(void *ctx) {
  struct asrc_radio_ctx *s = (struct asrc_radio_ctx *)ctx;
  if (!is_valid_ctx(s)) {
    return;
  }
  close_socket_fd(s);
}

static const asrc_radio_ops_t s_radio_ops = {
    .open = radio_open_impl,
    .read = radio_read_impl,
    .close = radio_close_impl,
};

/* ====================================================================
 * 6. Publiczne API z asrc_radio.h
 * ==================================================================== */

asrc_radio_err_t asrc_radio_init(asrc_radio_handle_storage_t *storage,
                                 const asrc_radio_cfg_t *cfg,
                                 asrc_radio_t *out_src) {
  if (out_src) {
    *out_src = NULL;
  }
  if (!storage || !out_src) {
    return ASRC_RADIO_ERR_ARG;
  }

  struct asrc_radio_ctx *s = (struct asrc_radio_ctx *)storage;
  memset(s, 0, sizeof(*s));

  s->magic = ASRC_RADIO_CTX_MAGIC;
  s->sock_fd = -1;
  atomic_init(&s->abort_req, false);

  if (cfg) {
    s->cfg = *cfg;
  }
  if (s->cfg.connect_timeout_ms == 0U) {
    s->cfg.connect_timeout_ms = ASRC_RADIO_DEFAULT_CONN_TMO_MS;
  }
  if (s->cfg.read_timeout_ms == 0U) {
    s->cfg.read_timeout_ms = ASRC_RADIO_DEFAULT_READ_TMO_MS;
  }
  if (s->cfg.poll_step_ms == 0U) {
    s->cfg.poll_step_ms = ASRC_RADIO_DEFAULT_POLL_MS;
  }
  if (s->cfg.max_redirects == 0U) {
    s->cfg.max_redirects = ASRC_RADIO_DEFAULT_MAX_REDIRECTS;
  }

  *out_src = s;
  return ASRC_RADIO_OK;
}

void asrc_radio_deinit(asrc_radio_t src) {
  if (!is_valid_ctx(src)) {
    return;
  }
  close_socket_fd(src);
  src->magic = 0U;
  memset(src, 0, sizeof(*src));
}

asrc_radio_err_t asrc_radio_set_url(asrc_radio_t src, const char *url) {
  if (!is_valid_ctx(src) || !url || url[0] == '\0') {
    return ASRC_RADIO_ERR_ARG;
  }
  if (strlen(url) >= sizeof(src->url)) {
    return ASRC_RADIO_ERR_ARG;
  }
  if (ci_cmp_prefix(url, "http://") != 0 &&
      ci_cmp_prefix(url, "https://") != 0) {
    return ASRC_RADIO_ERR_ARG;
  }

  atomic_store(&src->abort_req, false);
  copy_str_bounded(src->url, sizeof(src->url), url);
  return ASRC_RADIO_OK;
}

asrc_radio_err_t asrc_radio_set_meta_cb(asrc_radio_t src,
                                        asrc_radio_on_meta_cb_t on_meta,
                                        void *user_ctx) {
  if (!is_valid_ctx(src)) {
    return ASRC_RADIO_ERR_ARG;
  }
  src->cfg.on_meta = on_meta;
  src->cfg.user_ctx = user_ctx;
  return ASRC_RADIO_OK;
}

void asrc_radio_abort(asrc_radio_t src) {
  if (!is_valid_ctx(src)) {
    return;
  }
  atomic_store(&src->abort_req, true);
}

void asrc_radio_clear_abort(asrc_radio_t src) {
  if (!is_valid_ctx(src)) {
    return;
  }
  atomic_store(&src->abort_req, false);
}

asrc_radio_err_t asrc_radio_get_info(asrc_radio_t src,
                                     asrc_radio_info_t *out_info) {
  if (!is_valid_ctx(src) || !out_info) {
    return ASRC_RADIO_ERR_ARG;
  }
  *out_info = src->info;
  return ASRC_RADIO_OK;
}

const asrc_radio_ops_t *asrc_radio_get_ops(void) { return &s_radio_ops; }

asrc_radio_diag_t asrc_radio_get_diag(asrc_radio_t src) {
  asrc_radio_diag_t empty = {0};
  if (!is_valid_ctx(src)) {
    return empty;
  }
  return src->diag;
}

void asrc_radio_reset_diag(asrc_radio_t src) {
  if (!is_valid_ctx(src)) {
    return;
  }
  bool connected = src->diag.is_connected;
  memset(&src->diag, 0, sizeof(src->diag));
  src->diag.is_connected = connected;
}

const char *asrc_radio_err_to_str(asrc_radio_err_t err) {
  switch (err) {
  case ASRC_RADIO_OK:
    return "OK";
  case ASRC_RADIO_ERR_ARG:
    return "INVALID_ARG";
  case ASRC_RADIO_ERR_STATE:
    return "STATE";
  case ASRC_RADIO_ERR_NO_MEM:
    return "NO_MEM";
  case ASRC_RADIO_ERR_NET:
    return "NET";
  case ASRC_RADIO_ERR_TIMEOUT:
    return "TIMEOUT";
  case ASRC_RADIO_ERR_PROTO:
    return "PROTO";
  case ASRC_RADIO_ERR_UNSUPPORTED:
    return "UNSUPPORTED";
  case ASRC_RADIO_ERR_ABORTED:
    return "ABORTED";
  default:
    return "UNKNOWN";
  }
}

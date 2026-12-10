/**
 * @file ctrl_srv.c
 * @brief TCP command server implementation (static allocation, single task).
 */
#include "ctrl_srv.h"
#include "app_proto.h"
#include <arpa/inet.h>
#include <errno.h>
#include <esp_log.h>
#include <fcntl.h>
#include <lwip/sockets.h>
#include <string.h>
#include <unistd.h>

#define SRV_LISTEN_BACKLOG 5
#define SRV_SELECT_TIMEOUT_MS 1000
#define SRV_STOP_TIMEOUT_MS 2000
#define SRV_LOCK_TIMEOUT_MS 100
#define SRV_RECV_TMP_SIZE 256

typedef struct {
  int fd;
  bool in_use;
  bool discarding;
  char rx_buf[CTRL_SRV_RX_BUF_SIZE];
  size_t rx_len;
  TickType_t last_activity;
} ctrl_cli_t;

struct ctrl_srv_s {
  ctrl_srv_cfg_t cfg;
  uint16_t port;

  StackType_t task_stack[CTRL_SRV_TASK_STACK / sizeof(StackType_t)];
  StaticTask_t task_tcb;
  TaskHandle_t task_h;

  StaticSemaphore_t lock_buf;
  SemaphoreHandle_t lock;

  StaticSemaphore_t started_buf;
  SemaphoreHandle_t started_sem;

  StaticSemaphore_t stopped_buf;
  SemaphoreHandle_t stopped_sem;

  volatile bool running;
  bool start_ok;
  int listen_fd;

  ctrl_cli_t cli[CTRL_SRV_MAX_CLIENTS];
  ctrl_srv_diag_t diag;
};

_Static_assert(sizeof(struct ctrl_srv_s) <= CTRL_SRV_STORAGE_SIZE,
               "increase CTRL_SRV_STORAGE_SIZE");

/* ============================================================================
 * Helpers (wymagają trzymania srv->lock, chyba że zaznaczono inaczej)
 * ============================================================================ */

static int find_free_locked(ctrl_srv_t srv) {
  for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
    if (!srv->cli[i].in_use) {
      return i;
    }
  }
  return -1;
}

static int find_by_fd_locked(ctrl_srv_t srv, int fd) {
  for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
    if (srv->cli[i].in_use && srv->cli[i].fd == fd) {
      return i;
    }
  }
  return -1;
}

static int add_client_locked(ctrl_srv_t srv, int fd) {
  int idx = find_free_locked(srv);
  if (idx < 0) {
    return -1;
  }
  srv->cli[idx].fd = fd;
  srv->cli[idx].in_use = true;
  srv->cli[idx].discarding = false;
  srv->cli[idx].rx_len = 0;
  srv->cli[idx].last_activity = xTaskGetTickCount();

  srv->diag.total_connections++;
  srv->diag.current_clients++;
  return idx;
}

/* Zwalnia slot i zwraca fd do zamknięcia poza mutexem */
static int remove_client_locked(ctrl_srv_t srv, int idx) {
  if (idx < 0 || idx >= CTRL_SRV_MAX_CLIENTS || !srv->cli[idx].in_use) {
    return -1;
  }
  int fd = srv->cli[idx].fd;
  srv->cli[idx].fd = -1;
  srv->cli[idx].in_use = false;
  srv->cli[idx].discarding = false;
  srv->cli[idx].rx_len = 0;

  if (srv->diag.current_clients > 0) {
    srv->diag.current_clients--;
  }
  return fd;
}

/* Powiadamia warstwę APP o podłączeniu lub rozłączeniu klienta (poza mutexem) */
static void emit_client_evt(ctrl_srv_t srv, app_evt_id_t evt_id, int fd) {
  if (fd < 0 || !srv->cfg.on_evt) {
    return;
  }
  app_evt_t evt = {
      .evt_id = evt_id,
      .timestamp_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS),
      .args.ctrl_srv.client_fd = fd,
  };
  srv->cfg.on_evt(srv->cfg.user_ctx, &evt);
}

/* Dopisuje odebrane bajty do bufora liniowego klienta */
static void append_rx_locked(ctrl_srv_t srv, int idx, const char *data,
                             size_t len) {
  ctrl_cli_t *cli = &srv->cli[idx];
  srv->diag.rx_bytes += (uint32_t)len;
  cli->last_activity = xTaskGetTickCount();
  size_t pos = 0;

  /* Tryb odrzucania reszty zbyt długiej linii aż do napotkania '\n' */
  if (cli->discarding) {
    size_t i = 0;
    for (; i < len; i++) {
      if (data[i] == '\n') {
        break;
      }
    }
    if (i == len) {
      return;
    }
    cli->discarding = false;
    cli->rx_len = 0;
    pos = i + 1;
    if (pos >= len) {
      return;
    }
  }

  size_t rem_len = len - pos;
  const char *rem_data = data + pos;

  /* Przepełnienie bufora pojedynczej linii */
  if (cli->rx_len + rem_len >= CTRL_SRV_RX_BUF_SIZE) {
    cli->rx_len = 0;
    cli->discarding = true;
    srv->diag.dropped_lines++;
    CTRL_SRV_LOGW("rx overflow fd=%d, line dropped", cli->fd);

    for (size_t i = 0; i < rem_len; i++) {
      if (rem_data[i] == '\n') {
        cli->discarding = false;
        size_t after = rem_len - (i + 1);
        if (after > 0 && after < CTRL_SRV_RX_BUF_SIZE) {
          memcpy(cli->rx_buf, rem_data + i + 1, after);
          cli->rx_len = after;
        }
        break;
      }
    }
    return;
  }

  memcpy(cli->rx_buf + cli->rx_len, rem_data, rem_len);
  cli->rx_len += rem_len;
}

/* Wyciąga kompletną linię zakończoną '\n' (usuwa opcjonalne '\r') */
static int extract_line_locked(ctrl_srv_t srv, int idx, char *out,
                               size_t out_size) {
  ctrl_cli_t *cli = &srv->cli[idx];
  for (size_t i = 0; i < cli->rx_len; i++) {
    if (cli->rx_buf[i] != '\n') {
      continue;
    }

    size_t line_len = i;
    if (line_len > 0 && cli->rx_buf[line_len - 1] == '\r') {
      line_len--;
    }

    size_t remain = cli->rx_len - (i + 1);
    if (line_len >= out_size) {
      memmove(cli->rx_buf, cli->rx_buf + i + 1, remain);
      cli->rx_len = remain;
      srv->diag.dropped_lines++;
      return -2;
    }

    memcpy(out, cli->rx_buf, line_len);
    out[line_len] = '\0';
    memmove(cli->rx_buf, cli->rx_buf + i + 1, remain);
    cli->rx_len = remain;
    srv->diag.rx_lines++;
    return (int)line_len;
  }
  return -1;
}

/* Rozłącza klientów bezczynnych dłużej niż CTRL_SRV_IDLE_TIMEOUT_MS */
static void check_idle_clients(ctrl_srv_t srv) {
  if (CTRL_SRV_IDLE_TIMEOUT_MS == 0) {
    return;
  }

  TickType_t now = xTaskGetTickCount();
  TickType_t timeout_ticks = pdMS_TO_TICKS(CTRL_SRV_IDLE_TIMEOUT_MS);
  int to_close[CTRL_SRV_MAX_CLIENTS];
  int n_close = 0;

  if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) != pdTRUE) {
    return;
  }
  for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
    if (srv->cli[i].in_use &&
        (now - srv->cli[i].last_activity) > timeout_ticks) {
      int fd = remove_client_locked(srv, i);
      if (fd >= 0 && n_close < CTRL_SRV_MAX_CLIENTS) {
        to_close[n_close++] = fd;
      }
    }
  }
  xSemaphoreGive(srv->lock);

  for (int i = 0; i < n_close; i++) {
    CTRL_SRV_LOGI("idle timeout, close fd=%d", to_close[i]);
    close(to_close[i]);
    emit_client_evt(srv, APP_EVT_CTRL_SRV_DELETE_CLIENT, to_close[i]);
  }
}

/* ============================================================================
 * Obsługa gniazd klientów i głównego taska
 * ============================================================================ */

static void handle_readable_clients(ctrl_srv_t srv, fd_set *read_fds) {
  char tmp[SRV_RECV_TMP_SIZE];
  char line[CTRL_SRV_RX_BUF_SIZE];
  int to_close[CTRL_SRV_MAX_CLIENTS];
  int n_close = 0;

  for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
    int fd = -1;

    if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) !=
        pdTRUE) {
      continue;
    }
    if (srv->cli[i].in_use && srv->cli[i].fd >= 0 &&
        FD_ISSET(srv->cli[i].fd, read_fds)) {
      fd = srv->cli[i].fd;
    }
    xSemaphoreGive(srv->lock);

    if (fd < 0) {
      continue;
    }

    int r = recv(fd, tmp, sizeof(tmp), 0);
    if (r == 0 || (r < 0 && errno != EWOULDBLOCK && errno != EAGAIN &&
                   errno != EINTR)) {
      if (r < 0) {
        CTRL_SRV_LOGW("recv fd=%d errno=%d, disconnect", fd, errno);
      } else {
        CTRL_SRV_LOGI("client fd=%d disconnected", fd);
      }

      if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) ==
          pdTRUE) {
        int idx = find_by_fd_locked(srv, fd);
        if (idx >= 0) {
          int cfd = remove_client_locked(srv, idx);
          if (cfd >= 0 && n_close < CTRL_SRV_MAX_CLIENTS) {
            to_close[n_close++] = cfd;
          }
        }
        xSemaphoreGive(srv->lock);
      }
      continue;
    }

    if (r < 0) {
      continue; /* EWOULDBLOCK / EAGAIN / EINTR */
    }

    /* Dopisanie surowych bajtów do bufora klienta */
    if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) !=
        pdTRUE) {
      continue;
    }
    int idx = find_by_fd_locked(srv, fd);
    if (idx < 0) {
      xSemaphoreGive(srv->lock);
      continue;
    }
    append_rx_locked(srv, idx, tmp, (size_t)r);
    xSemaphoreGive(srv->lock);

    /* Ekstrakcja i parsowanie wszystkich kompletnych linii POZA mutexem */
    while (1) {
      if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) !=
          pdTRUE) {
        break;
      }
      idx = find_by_fd_locked(srv, fd);
      if (idx < 0) {
        xSemaphoreGive(srv->lock);
        break;
      }
      int line_len = extract_line_locked(srv, idx, line, sizeof(line));
      xSemaphoreGive(srv->lock);

      if (line_len == -1) {
        break; /* Brak pełnej linii */
      }
      if (line_len == -2) {
        continue; /* Linia za długa — już odrzucona */
      }

      app_cmd_t cmd;
      app_proto_err_t perr = app_proto_parse_line(
          line, (size_t)line_len, APP_CMD_ORIGIN_SRV, fd, &cmd);

      if (perr != APP_PROTO_OK) {
        if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) ==
            pdTRUE) {
          srv->diag.dropped_lines++;
          xSemaphoreGive(srv->lock);
        }
        char err_buf[128];
        int err_len =
            app_proto_serialize_err(NULL, perr, err_buf, sizeof(err_buf));
        if (err_len > 0) {
          ctrl_srv_send_to(srv, fd, err_buf, (size_t)err_len);
        }
      } else if (srv->cfg.on_cmd) {
        srv->cfg.on_cmd(srv->cfg.user_ctx, &cmd);
      }
    }
  }

  for (int i = 0; i < n_close; i++) {
    close(to_close[i]);
    emit_client_evt(srv, APP_EVT_CTRL_SRV_DELETE_CLIENT, to_close[i]);
  }
}

static void ctrl_srv_task(void *arg) {
  ctrl_srv_t srv = (ctrl_srv_t)arg;

  int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (listen_fd < 0) {
    CTRL_SRV_LOGE("socket failed errno=%d", errno);
    srv->start_ok = false;
    srv->running = false;
    xSemaphoreGive(srv->started_sem);
    xSemaphoreGive(srv->stopped_sem);
    vTaskDelete(NULL);
    return;
  }

  srv->listen_fd = listen_fd;
  int opt = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_ANY),
      .sin_port = htons(srv->port),
  };

  if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(listen_fd, SRV_LISTEN_BACKLOG) != 0) {
    CTRL_SRV_LOGE("bind/listen on port %u failed errno=%d", srv->port, errno);
    close(listen_fd);
    srv->listen_fd = -1;
    srv->start_ok = false;
    srv->running = false;
    xSemaphoreGive(srv->started_sem);
    xSemaphoreGive(srv->stopped_sem);
    vTaskDelete(NULL);
    return;
  }

  int flags = fcntl(listen_fd, F_GETFL, 0);
  fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);

  CTRL_SRV_LOGI("listening on port %u (max %d clients)", srv->port,
                CTRL_SRV_MAX_CLIENTS);
  srv->start_ok = true;
  xSemaphoreGive(srv->started_sem);

  while (srv->running) {
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(listen_fd, &read_fds);
    int max_fd = listen_fd;

    if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) ==
        pdTRUE) {
      for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
        int cfd = srv->cli[i].fd;
        if (srv->cli[i].in_use && cfd >= 0 && cfd < FD_SETSIZE) {
          FD_SET(cfd, &read_fds);
          if (cfd > max_fd) {
            max_fd = cfd;
          }
        }
      }
      xSemaphoreGive(srv->lock);
    }

    if (max_fd >= FD_SETSIZE) {
      CTRL_SRV_LOGE("max_fd %d >= FD_SETSIZE", max_fd);
      break;
    }

    struct timeval tv = {
        .tv_sec = SRV_SELECT_TIMEOUT_MS / 1000,
        .tv_usec = (SRV_SELECT_TIMEOUT_MS % 1000) * 1000,
    };

    int ret = select(max_fd + 1, &read_fds, NULL, NULL, &tv);
    if (ret < 0) {
      if (errno == EINTR) {
        continue;
      }
      CTRL_SRV_LOGE("select failed errno=%d", errno);
      break;
    }

    if (ret == 0) {
      check_idle_clients(srv);
      continue;
    }

    /* 1. Obsługa nowych połączeń */
    if (FD_ISSET(listen_fd, &read_fds)) {
      while (1) {
        struct sockaddr_in cli_addr;
        socklen_t len = sizeof(cli_addr);
        int new_fd = accept(listen_fd, (struct sockaddr *)&cli_addr, &len);
        if (new_fd < 0) {
          if (errno == EWOULDBLOCK || errno == EAGAIN) {
            break; /* Kolejka połączeń opróżniona */
          }
          if (errno == ECONNABORTED) {
            continue;
          }
          /* Ochrona przed WDT przy błędach typu EMFILE/ENFILE */
          CTRL_SRV_LOGW("accept failed errno=%d", errno);
          vTaskDelay(pdMS_TO_TICKS(10));
          break;
        }

        int cflags = fcntl(new_fd, F_GETFL, 0);
        fcntl(new_fd, F_SETFL, cflags | O_NONBLOCK);

        int idx = -1;
        if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) ==
            pdTRUE) {
          idx = add_client_locked(srv, new_fd);
          xSemaphoreGive(srv->lock);
        }

        if (idx < 0) {
          CTRL_SRV_LOGW("max clients reached, closing fd=%d", new_fd);
          close(new_fd);
          continue;
        }

        CTRL_SRV_LOGI("new client fd=%d ip=%s", new_fd,
                      inet_ntoa(cli_addr.sin_addr));
        emit_client_evt(srv, APP_EVT_CTRL_SRV_NEW_CLIENT, new_fd);
      }
    }

    /* 2. Obsługa danych od podłączonych klientów */
    handle_readable_clients(srv, &read_fds);

    /* 3. Weryfikacja nieaktywnych sesji niezależnie od ruchu innych klientów */
    check_idle_clients(srv);
  }

  /* Sprzątanie po wyjściu z pętli */
  CTRL_SRV_LOGI("task cleanup");
  close(listen_fd);
  srv->listen_fd = -1;

  int to_close[CTRL_SRV_MAX_CLIENTS];
  int n_close = 0;
  if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) == pdTRUE) {
    for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
      int fd = remove_client_locked(srv, i);
      if (fd >= 0 && n_close < CTRL_SRV_MAX_CLIENTS) {
        to_close[n_close++] = fd;
      }
    }
    xSemaphoreGive(srv->lock);
  }

  for (int i = 0; i < n_close; i++) {
    close(to_close[i]);
    emit_client_evt(srv, APP_EVT_CTRL_SRV_DELETE_CLIENT, to_close[i]);
  }

  srv->running = false;
  srv->task_h = NULL;
  xSemaphoreGive(srv->stopped_sem);
  vTaskDelete(NULL);
}

/* ============================================================================
 * Public API
 * ============================================================================ */

ctrl_srv_err_t ctrl_srv_init(ctrl_srv_handle_storage_t *storage,
                             const ctrl_srv_cfg_t *cfg, ctrl_srv_t *out) {
  if (!storage || !cfg || !out) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }

  struct ctrl_srv_s *srv = (struct ctrl_srv_s *)storage;
  memset(srv, 0, sizeof(*srv));

  srv->cfg = *cfg;
  srv->port = (cfg->port != 0) ? cfg->port : CTRL_SRV_DEFAULT_PORT;
  srv->listen_fd = -1;
  srv->running = false;
  srv->start_ok = false;

  for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
    srv->cli[i].fd = -1;
    srv->cli[i].in_use = false;
  }

  srv->lock = xSemaphoreCreateMutexStatic(&srv->lock_buf);
  srv->started_sem = xSemaphoreCreateBinaryStatic(&srv->started_buf);
  srv->stopped_sem = xSemaphoreCreateBinaryStatic(&srv->stopped_buf);

  if (!srv->lock || !srv->started_sem || !srv->stopped_sem) {
    return CTRL_SRV_ERR_NO_MEM;
  }

  *out = srv;
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_destroy(ctrl_srv_t srv) {
  if (!srv) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (srv->running) {
    ctrl_srv_stop(srv);
  } else if (srv->task_h != NULL) {
    xSemaphoreTake(srv->stopped_sem, pdMS_TO_TICKS(SRV_STOP_TIMEOUT_MS));
    srv->task_h = NULL;
  }

  srv->lock = NULL;
  srv->started_sem = NULL;
  srv->stopped_sem = NULL;
  srv->listen_fd = -1;
  srv->running = false;
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_start(ctrl_srv_t srv) {
  if (!srv || !srv->lock || !srv->started_sem || !srv->stopped_sem) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (srv->running) {
    return CTRL_SRV_ERR_ALREADY_STARTED;
  }

  xSemaphoreTake(srv->started_sem, 0);
  xSemaphoreTake(srv->stopped_sem, 0);
  srv->start_ok = false;
  srv->running = true;

  srv->task_h = xTaskCreateStaticPinnedToCore(
      ctrl_srv_task, "ctrl_srv", CTRL_SRV_TASK_STACK / sizeof(StackType_t), srv,
      CTRL_SRV_TASK_PRIO, srv->task_stack, &srv->task_tcb, CTRL_SRV_TASK_CORE);

  if (!srv->task_h) {
    srv->running = false;
    return CTRL_SRV_ERR_NO_MEM;
  }

  if (xSemaphoreTake(srv->started_sem, pdMS_TO_TICKS(1000)) != pdTRUE) {
    CTRL_SRV_LOGE("task did not report start");
    srv->running = false;
    if (srv->listen_fd != -1) {
      shutdown(srv->listen_fd, SHUT_RDWR);
    }
    xSemaphoreTake(srv->stopped_sem, pdMS_TO_TICKS(1000));
    srv->task_h = NULL;
    return CTRL_SRV_ERR_FAIL;
  }

  if (!srv->start_ok) {
    xSemaphoreTake(srv->stopped_sem, pdMS_TO_TICKS(1000));
    srv->running = false;
    srv->task_h = NULL;
    return CTRL_SRV_ERR_FAIL;
  }

  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_stop(ctrl_srv_t srv) {
  if (!srv || !srv->lock || !srv->stopped_sem) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (!srv->running) {
    return CTRL_SRV_ERR_NOT_STARTED;
  }

  srv->running = false;
  if (srv->listen_fd != -1) {
    shutdown(srv->listen_fd, SHUT_RDWR);
  }

  if (xSemaphoreTake(srv->stopped_sem, pdMS_TO_TICKS(SRV_STOP_TIMEOUT_MS)) !=
      pdTRUE) {
    CTRL_SRV_LOGE("task did not exit cleanly");
    return CTRL_SRV_ERR_FAIL;
  }

  srv->task_h = NULL;
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_send_to(ctrl_srv_t srv, int fd, const char *data,
                                size_t len) {
  if (!srv || !data || len == 0 || !srv->lock) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (!srv->running) {
    return CTRL_SRV_ERR_NOT_STARTED;
  }

  if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) != pdTRUE) {
    return CTRL_SRV_ERR_FAIL;
  }

  int idx = find_by_fd_locked(srv, fd);
  if (idx < 0) {
    xSemaphoreGive(srv->lock);
    return CTRL_SRV_ERR_NO_CLIENT;
  }

  int n = send(fd, data, len, 0);
  ctrl_srv_err_t ret = CTRL_SRV_OK;
  int fd_to_close = -1;

  if (n < 0) {
    if (errno == EWOULDBLOCK || errno == EAGAIN) {
      ret = CTRL_SRV_ERR_WOULD_BLOCK;
    } else {
      CTRL_SRV_LOGW("send fd=%d errno=%d, disconnect", fd, errno);
      fd_to_close = remove_client_locked(srv, idx);
      ret = CTRL_SRV_ERR_FAIL;
    }
  } else {
    srv->diag.tx_bytes += (uint32_t)n;
    srv->cli[idx].last_activity = xTaskGetTickCount();
    if ((size_t)n < len) {
      ret = CTRL_SRV_ERR_WOULD_BLOCK;
    }
  }

  xSemaphoreGive(srv->lock);

  if (fd_to_close >= 0) {
    close(fd_to_close);
    emit_client_evt(srv, APP_EVT_CTRL_SRV_DELETE_CLIENT, fd_to_close);
  }
  return ret;
}

ctrl_srv_err_t ctrl_srv_send_all(ctrl_srv_t srv, const char *data, size_t len) {
  if (!srv || !data || len == 0 || !srv->lock) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (!srv->running) {
    return CTRL_SRV_ERR_NOT_STARTED;
  }

  if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) != pdTRUE) {
    return CTRL_SRV_ERR_FAIL;
  }

  int to_close[CTRL_SRV_MAX_CLIENTS];
  int n_close = 0;
  int sent_cnt = 0;

  for (int i = 0; i < CTRL_SRV_MAX_CLIENTS; i++) {
    if (!srv->cli[i].in_use) {
      continue;
    }
    int cfd = srv->cli[i].fd;
    int n = send(cfd, data, len, 0);
    if (n < 0) {
      if (errno == EWOULDBLOCK || errno == EAGAIN) {
        continue;
      }
      int removed_fd = remove_client_locked(srv, i);
      if (removed_fd >= 0 && n_close < CTRL_SRV_MAX_CLIENTS) {
        to_close[n_close++] = removed_fd;
      }
    } else {
      srv->diag.tx_bytes += (uint32_t)n;
      srv->cli[i].last_activity = xTaskGetTickCount();
      sent_cnt++;
    }
  }

  xSemaphoreGive(srv->lock);

  for (int i = 0; i < n_close; i++) {
    close(to_close[i]);
    emit_client_evt(srv, APP_EVT_CTRL_SRV_DELETE_CLIENT, to_close[i]);
  }

  if (sent_cnt == 0 && n_close > 0) {
    return CTRL_SRV_ERR_FAIL;
  }
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_get_diag(ctrl_srv_t srv, ctrl_srv_diag_t *out) {
  if (!srv || !out || !srv->lock) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) != pdTRUE) {
    return CTRL_SRV_ERR_FAIL;
  }
  *out = srv->diag;
  xSemaphoreGive(srv->lock);
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_reset_diag(ctrl_srv_t srv) {
  if (!srv || !srv->lock) {
    return CTRL_SRV_ERR_INVALID_ARG;
  }
  if (xSemaphoreTake(srv->lock, pdMS_TO_TICKS(SRV_LOCK_TIMEOUT_MS)) != pdTRUE) {
    return CTRL_SRV_ERR_FAIL;
  }
  uint32_t cur = srv->diag.current_clients;
  memset(&srv->diag, 0, sizeof(srv->diag));
  srv->diag.current_clients = cur;
  xSemaphoreGive(srv->lock);
  return CTRL_SRV_OK;
}

const char *ctrl_srv_err_to_str(ctrl_srv_err_t err) {
  switch (err) {
  case CTRL_SRV_OK:
    return "OK";
  case CTRL_SRV_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case CTRL_SRV_ERR_FAIL:
    return "FAIL";
  case CTRL_SRV_ERR_NO_MEM:
    return "NO_MEM";
  case CTRL_SRV_ERR_ALREADY_STARTED:
    return "ALREADY_STARTED";
  case CTRL_SRV_ERR_NOT_STARTED:
    return "NOT_STARTED";
  case CTRL_SRV_ERR_NO_CLIENT:
    return "NO_CLIENT";
  case CTRL_SRV_ERR_WOULD_BLOCK:
    return "WOULD_BLOCK";
  default:
    return "UNKNOWN";
  }
}
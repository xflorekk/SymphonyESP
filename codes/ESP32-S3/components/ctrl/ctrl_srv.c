#include "ctrl_srv.h"
#include "app_config.h" // Dla APP_LOGI
#include "app_proto.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <string.h>
#include <unistd.h>

#define SRV_SELECT_TIMEOUT_MS 1000
#define SRV_RECV_TMP_SIZE 256

/* Struktura klienta */
typedef struct {
  int fd;
  bool in_use;
  bool discarding;
  char rx_buf[CTRL_SRV_RX_BUF_SIZE];
  size_t rx_len;
  TickType_t last_activity;
} ctrl_cli_t;

/* Główna struktura serwera */
struct ctrl_srv_s {
  ctrl_srv_cfg_t cfg;

  StackType_t stack[CTRL_SRV_TASK_STACK / sizeof(StackType_t)];
  StaticTask_t tcb;
  TaskHandle_t task_h;

  StaticSemaphore_t lock_buf;
  SemaphoreHandle_t lock;

  StaticSemaphore_t stopped_buf;
  SemaphoreHandle_t stopped_sem;

  volatile bool running;
  int listen_fd;
  ctrl_cli_t cli[CTRL_SRV_MAX_CLIENTS];

  ctrl_srv_diag_t diag;
};

_Static_assert(sizeof(struct ctrl_srv_s) <= CTRL_SRV_STORAGE_SIZE,
               "CTRL_SRV_STORAGE_SIZE too small");

/* ====================================================================
 * Pomocnicze funkcje klienta (wymagają trzymania mutexa)
 * ==================================================================== */
static int find_free_slot_locked(ctrl_srv_t srv) {
  for (int i = 0; i < srv->cfg.max_clients; i++) {
    if (!srv->cli[i].in_use)
      return i;
  }
  return -1;
}

static int find_slot_by_fd_locked(ctrl_srv_t srv, int fd) {
  for (int i = 0; i < srv->cfg.max_clients; i++) {
    if (srv->cli[i].in_use && srv->cli[i].fd == fd)
      return i;
  }
  return -1;
}

/* Dodawanie danych do bufora z obsługą przepełnienia (discarding) */
static void append_rx_locked(ctrl_srv_t srv, int idx, const char *data,
                             size_t len) {
  ctrl_cli_t *cli = &srv->cli[idx];
  cli->last_activity = xTaskGetTickCount();
  size_t pos = 0;

  if (cli->discarding) {
    size_t i = 0;
    for (; i < len; i++) {
      if (data[i] == '\n')
        break;
    }
    if (i == len)
      return; // Nadal śmieci, brak końca linii

    cli->discarding = false;
    cli->rx_len = 0;
    pos = i + 1;
    if (pos >= len)
      return;
  }

  size_t rem_len = len - pos;
  const char *rem_data = data + pos;

  if (cli->rx_len + rem_len >= CTRL_SRV_RX_BUF_SIZE) {
    cli->rx_len = 0;
    cli->discarding = true;
    APP_LOGW("CtrlSrv: rx overflow fd=%d, line dropped", cli->fd);

    // Szukamy końca linii w pozostałej części
    for (size_t i = 0; i < rem_len; i++) {
      if (rem_data[i] == '\n') {
        cli->discarding = false;
        size_t after = rem_len - (i + 1);
        if (after > 0) {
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

/* Wyciąganie linii z bufora RX */
static int extract_line_locked(ctrl_srv_t srv, int idx, char *out,
                               size_t out_size) {
  ctrl_cli_t *cli = &srv->cli[idx];
  for (size_t i = 0; i < cli->rx_len; i++) {
    if (cli->rx_buf[i] != '\n')
      continue;

    size_t line_len = i;
    if (line_len > 0 && cli->rx_buf[line_len - 1] == '\r')
      line_len--;

    size_t remain = cli->rx_len - (i + 1);
    if (line_len >= out_size) {
      memmove(cli->rx_buf, cli->rx_buf + i + 1, remain);
      cli->rx_len = remain;
      return -2; // Linia za długa dla out_size
    }

    memcpy(out, cli->rx_buf, line_len);
    out[line_len] = '\0';
    memmove(cli->rx_buf, cli->rx_buf + i + 1, remain);
    cli->rx_len = remain;
    return (int)line_len;
  }
  return -1; // Brak pełnej linii
}

/* Zamykanie nieaktywnych klientów */
/* Zamykanie nieaktywnych klientów */
static void check_idle_clients(ctrl_srv_t srv) {
  if (srv->cfg.idle_timeout_ms == 0)
    return;

  TickType_t now = xTaskGetTickCount();
  TickType_t timeout_ticks = pdMS_TO_TICKS(srv->cfg.idle_timeout_ms);

  xSemaphoreTake(srv->lock, portMAX_DELAY);
  for (int i = 0; i < srv->cfg.max_clients; i++) {
    if (srv->cli[i].in_use &&
        (now - srv->cli[i].last_activity) > timeout_ticks) {
      APP_LOGI("CtrlSrv: idle timeout, closed fd=%d", srv->cli[i].fd);
      close(srv->cli[i].fd);
      srv->cli[i].in_use = false;
      srv->cli[i].fd = -1; // <-- KLUCZOWE: resetujemy fd!
      srv->diag.current_clients--;
    }
  }
  xSemaphoreGive(srv->lock);
}

/* ====================================================================
 * Główny Task Serwera
 * ==================================================================== */
static void ctrl_srv_task(void *arg) {
  ctrl_srv_t srv = (ctrl_srv_t)arg;

  int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (listen_fd < 0)
    goto cleanup;

  int opt = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_ANY),
      .sin_port = htons(srv->cfg.port),
  };

  if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(listen_fd, 5) != 0) {
    APP_LOGE("CtrlSrv: bind/listen failed errno=%d", errno);
    close(listen_fd);
    goto cleanup;
  }

  int flags = fcntl(listen_fd, F_GETFL, 0);
  fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
  srv->listen_fd = listen_fd;
  APP_LOGI("CtrlSrv: listening on port %u", srv->cfg.port);

  char tmp_buf[SRV_RECV_TMP_SIZE];
  char line_buf[CTRL_SRV_RX_BUF_SIZE];

  while (srv->running) {
    // 1. Akceptacja nowych klientów (w pętli, aby opróżnić kolejkę)
    while (1) {
      struct sockaddr_in cli_addr;
      socklen_t len = sizeof(cli_addr);
      int new_fd = accept(listen_fd, (struct sockaddr *)&cli_addr, &len);

      if (new_fd < 0) {
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
          APP_LOGW("CtrlSrv: accept failed errno=%d", errno);
        }
        break;
      }

      int cflags = fcntl(new_fd, F_GETFL, 0);
      fcntl(new_fd, F_SETFL, cflags | O_NONBLOCK);

      xSemaphoreTake(srv->lock, portMAX_DELAY);
      int idx = find_free_slot_locked(srv);
      if (idx >= 0) {
        srv->cli[idx].fd = new_fd;
        srv->cli[idx].in_use = true;
        srv->cli[idx].rx_len = 0;
        srv->cli[idx].discarding = false;
        srv->cli[idx].last_activity = xTaskGetTickCount();
        srv->diag.current_clients++;
        srv->diag.total_connections++;
        APP_LOGI("CtrlSrv: new client fd=%d", new_fd);
      } else {
        APP_LOGW("CtrlSrv: no free slots, closing fd=%d", new_fd);
        close(new_fd);
      }
      xSemaphoreGive(srv->lock);
    }

    // 2. Odbiór danych od klientów (nieblokujące recv)
    for (int i = 0; i < srv->cfg.max_clients; i++) {
      int fd = -1;
      xSemaphoreTake(srv->lock, portMAX_DELAY);
      if (srv->cli[i].in_use)
        fd = srv->cli[i].fd;
      xSemaphoreGive(srv->lock);

      if (fd < 0)
        continue;

      int r = recv(fd, tmp_buf, sizeof(tmp_buf), 0);
      if (r == 0 || (r < 0 && errno != EWOULDBLOCK && errno != EAGAIN)) {
        // Rozłączenie
        xSemaphoreTake(srv->lock, portMAX_DELAY);
        if (srv->cli[i].in_use) { // Sprawdzamy czy nie zostało już zamknięte
          close(fd);
          srv->cli[i].in_use = false;
          srv->cli[i].fd = -1;
          srv->diag.current_clients--;
          APP_LOGI("CtrlSrv: client fd=%d disconnected", fd);
        }
        xSemaphoreGive(srv->lock);
        continue;
      }

      if (r > 0) {
        srv->diag.rx_bytes += r;
        xSemaphoreTake(srv->lock, portMAX_DELAY);
        append_rx_locked(srv, i, tmp_buf, r);
        xSemaphoreGive(srv->lock);

        // Wyciąganie linii
        while (1) {
          xSemaphoreTake(srv->lock, portMAX_DELAY);
          int l = extract_line_locked(srv, i, line_buf, sizeof(line_buf));
          xSemaphoreGive(srv->lock);

          if (l < 0)
            break;

          srv->diag.rx_lines++;
          app_cmd_t cmd;
          app_proto_err_t perr =
              app_proto_parse_line(line_buf, l, APP_ORIGIN_SRV, fd, &cmd);

          if (perr != APP_PROTO_OK) {
            srv->diag.dropped_lines++;
            char err_buf[128];
            int err_len =
                app_proto_serialize_err(NULL, perr, err_buf, sizeof(err_buf));
            if (err_len > 0)
              send(fd, err_buf, err_len, 0);
          } else {
            if (srv->cfg.on_cmd)
              srv->cfg.on_cmd(srv->cfg.user_ctx, &cmd);
          }
        }
      }
    }

    // 3. Sprawdzenie timeoutów
    check_idle_clients(srv);

    // 4. KLUCZOWE: oddajemy CPU (10 ms). To zapobiega Watchdogowi.
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  // Sprzątanie
  close(listen_fd);
  xSemaphoreTake(srv->lock, portMAX_DELAY);
  for (int i = 0; i < srv->cfg.max_clients; i++) {
    if (srv->cli[i].in_use)
      close(srv->cli[i].fd);
  }
  xSemaphoreGive(srv->lock);

cleanup:
  srv->listen_fd = -1;
  srv->task_h = NULL;
  xSemaphoreGive(srv->stopped_sem);
  vTaskDelete(NULL);
}

/**
 * Server z select()
 */
/*
static void ctrl_srv_task(void *arg) {

  ctrl_srv_t srv = (ctrl_srv_t)arg;

  int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);

  if (listen_fd < 0)

    goto cleanup;

  int opt = 1;

  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  struct sockaddr_in addr = {

      .sin_family = AF_INET,

      .sin_addr.s_addr = htonl(INADDR_ANY),

      .sin_port = htons(srv->cfg.port),

  };

  if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||

      listen(listen_fd, 5) != 0) {

    APP_LOGE("CtrlSrv: bind/listen failed errno=%d", errno);

    close(listen_fd);

    goto cleanup;
  }

  int flags = fcntl(listen_fd, F_GETFL, 0);

  fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);

  srv->listen_fd = listen_fd;

  APP_LOGI("CtrlSrv: listening on port %u", srv->cfg.port);

  char tmp_buf[SRV_RECV_TMP_SIZE];

  char line_buf[CTRL_SRV_RX_BUF_SIZE];

  while (srv->running) {

    fd_set read_fds;

    FD_ZERO(&read_fds);

    FD_SET(listen_fd, &read_fds);

    int max_fd = listen_fd;

    xSemaphoreTake(srv->lock, portMAX_DELAY);

    for (int i = 0; i < srv->cfg.max_clients; i++) {

      if (srv->cli[i].in_use) {

        FD_SET(srv->cli[i].fd, &read_fds);

        if (srv->cli[i].fd > max_fd)

          max_fd = srv->cli[i].fd;
      }
    }

    xSemaphoreGive(srv->lock);

    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};

    int ret = select(max_fd + 1, &read_fds, NULL, NULL, &tv);

    if (ret < 0) {

      if (errno == EINTR)

        continue;

      APP_LOGE("CtrlSrv: select failed errno=%d", errno);

      break;
    }

    if (ret == 0) {

      check_idle_clients(srv);

      continue;
    }

    // Nowe połączenie

    if (FD_ISSET(listen_fd, &read_fds)) {

      struct sockaddr_in cli_addr;

      socklen_t len = sizeof(cli_addr);

      int new_fd = accept(listen_fd, (struct sockaddr *)&cli_addr, &len);

      if (new_fd >= 0) {

        int cflags = fcntl(new_fd, F_GETFL, 0);

        fcntl(new_fd, F_SETFL, cflags | O_NONBLOCK);

        xSemaphoreTake(srv->lock, portMAX_DELAY);

        int idx = find_free_slot_locked(srv);

        if (idx >= 0) {

          srv->cli[idx].fd = new_fd;

          srv->cli[idx].in_use = true;

          srv->cli[idx].rx_len = 0;

          srv->cli[idx].discarding = false;

          srv->cli[idx].last_activity = xTaskGetTickCount();

          APP_LOGI("CtrlSrv: new client fd=%d", new_fd);

          srv->diag.current_clients++;

          srv->diag.total_connections++;

        } else {

          close(new_fd);
        }

        xSemaphoreGive(srv->lock);
      }
    }

    // Dane od klientów

    for (int i = 0; i < srv->cfg.max_clients; i++) {

      int fd = -1;

      xSemaphoreTake(srv->lock, portMAX_DELAY);

      if (srv->cli[i].in_use && FD_ISSET(srv->cli[i].fd, &read_fds)) {

        fd = srv->cli[i].fd;
      }

      xSemaphoreGive(srv->lock);

      if (fd < 0)

        continue;

      int r = recv(fd, tmp_buf, sizeof(tmp_buf), 0);

      if (r == 0 || (r < 0 && errno != EWOULDBLOCK && errno != EAGAIN)) {

        // Rozłączenie

        xSemaphoreTake(srv->lock, portMAX_DELAY);

        int idx = find_slot_by_fd_locked(srv, fd);

        if (idx >= 0) {

          close(fd);

          srv->cli[idx].in_use = false;

          srv->cli[idx].fd = -1;

          APP_LOGI("CtrlSrv: client fd=%d disconnected", fd);

          srv->diag.current_clients--;
        }

        xSemaphoreGive(srv->lock);

        continue;
      }

      if (r > 0) {

        srv->diag.rx_bytes += r;

        xSemaphoreTake(srv->lock, portMAX_DELAY);

        int idx = find_slot_by_fd_locked(srv, fd);

        if (idx >= 0) {

          append_rx_locked(srv, idx, tmp_buf, r);
        }

        xSemaphoreGive(srv->lock);

        if (idx < 0)

          continue;

        // Wyciągamy kompletne linie POZA mutexem!

        while (1) {

          xSemaphoreTake(srv->lock, portMAX_DELAY);

          int l = extract_line_locked(srv, idx, line_buf, sizeof(line_buf));

          xSemaphoreGive(srv->lock);

          if (l < 0)

            break; // Brak linii

          // MAMY PEŁNĄ LINIĘ (mutex zwolniony - nie blokujemy innych klientów!)

          srv->diag.rx_lines++;

          app_cmd_t cmd;

          app_proto_err_t perr =

              app_proto_parse_line(line_buf, l, APP_ORIGIN_SRV, fd, &cmd);

          if (perr != APP_PROTO_OK) {

            srv->diag.dropped_lines++;

            char err_buf[128];

            int err_len =

                app_proto_serialize_err(NULL, perr, err_buf, sizeof(err_buf));

            if (err_len > 0)

              send(fd, err_buf, err_len, 0);

          } else {

            if (srv->cfg.on_cmd)

              srv->cfg.on_cmd(srv->cfg.user_ctx, &cmd);
          }
        }
      }
    }
  }

  // Sprzątanie

  close(listen_fd);

  xSemaphoreTake(srv->lock, portMAX_DELAY);

  for (int i = 0; i < srv->cfg.max_clients; i++) {

    if (srv->cli[i].in_use)

      close(srv->cli[i].fd);
  }

  xSemaphoreGive(srv->lock);

cleanup:

  srv->listen_fd = -1;

  srv->task_h = NULL;

  xSemaphoreGive(srv->stopped_sem); // Powiadamiamy stop()

  vTaskDelete(NULL);
}
*/

/* ====================================================================
 * Publiczne API
 * ==================================================================== */

ctrl_srv_err_t ctrl_srv_init(ctrl_srv_handle_storage_t *storage,
                             const ctrl_srv_cfg_t *cfg, ctrl_srv_t *out) {
  if (!storage || !cfg || !out)
    return CTRL_SRV_ERR_INVALID_ARG;

  struct ctrl_srv_s *srv = (struct ctrl_srv_s *)storage;
  memset(srv, 0, sizeof(*srv));
  srv->cfg = *cfg;
  srv->listen_fd = -1;

  srv->lock = xSemaphoreCreateMutexStatic(&srv->lock_buf);
  srv->stopped_sem = xSemaphoreCreateBinaryStatic(&srv->stopped_buf);
  if (!srv->lock || !srv->stopped_sem)
    return CTRL_SRV_ERR_NO_MEM;

  *out = srv;
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_start(ctrl_srv_t srv) {
  if (!srv)
    return CTRL_SRV_ERR_INVALID_ARG;
  if (srv->running)
    return CTRL_SRV_ERR_ALREADY_STARTED;

  xSemaphoreTake(srv->stopped_sem, 0); // Reset semafora
  srv->running = true;

  srv->task_h = xTaskCreateStaticPinnedToCore(
      ctrl_srv_task, "ctrl_srv", CTRL_SRV_TASK_STACK / sizeof(StackType_t), srv,
      CTRL_SRV_TASK_PRIO, srv->stack, &srv->tcb, CTRL_SRV_TASK_CORE);

  if (!srv->task_h) {
    srv->running = false;
    return CTRL_SRV_ERR_NO_MEM;
  }
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_stop(ctrl_srv_t srv) {
  if (!srv || !srv->running)
    return CTRL_SRV_ERR_NOT_STARTED;

  srv->running = false;
  // Czekamy maksymalnie 2 sekundy na wyjście taska
  if (xSemaphoreTake(srv->stopped_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
    APP_LOGE("CtrlSrv: task did not stop cleanly");
    return CTRL_SRV_ERR_FAIL;
  }
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_send_to(ctrl_srv_t srv, int fd, const char *data,
                                size_t len) {
  if (!srv || !data)
    return CTRL_SRV_ERR_INVALID_ARG;

  xSemaphoreTake(srv->lock, portMAX_DELAY);
  int idx = find_slot_by_fd_locked(srv, fd);
  if (idx >= 0) {
    send(fd, data, len, 0);
  }
  xSemaphoreGive(srv->lock);
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_send_all(ctrl_srv_t srv, const char *data, size_t len) {
  if (!srv || !data)
    return CTRL_SRV_ERR_INVALID_ARG;

  xSemaphoreTake(srv->lock, portMAX_DELAY);
  for (int i = 0; i < srv->cfg.max_clients; i++) {
    if (srv->cli[i].in_use) {
      send(srv->cli[i].fd, data, len, 0);
    }
  }
  xSemaphoreGive(srv->lock);
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_get_diag(ctrl_srv_t srv, ctrl_srv_diag_t *out) {
  if (!srv || !out)
    return CTRL_SRV_ERR_INVALID_ARG;
  xSemaphoreTake(srv->lock, portMAX_DELAY);
  *out = srv->diag;
  xSemaphoreGive(srv->lock);
  return CTRL_SRV_OK;
}

ctrl_srv_err_t ctrl_srv_reset_diag(ctrl_srv_t srv) {
  if (!srv)
    return CTRL_SRV_ERR_INVALID_ARG;
  xSemaphoreTake(srv->lock, portMAX_DELAY);
  uint32_t cur = srv->diag.current_clients; // Zachowujemy aktualne
  memset(&srv->diag, 0, sizeof(srv->diag));
  srv->diag.current_clients = cur;
  xSemaphoreGive(srv->lock);
  return CTRL_SRV_OK;
}
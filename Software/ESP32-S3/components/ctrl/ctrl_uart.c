/**
 * @file ctrl_uart.c
 */
#include "ctrl_uart.h"
#include "app_proto.h"

#include <string.h>

struct ctrl_uart_s {
  ctrl_uart_cfg_t cfg;

  char rx_line[CTRL_UART_RX_LINE_MAX];
  size_t rx_len;
  bool rx_overflow;

  StaticSemaphore_t tx_mutex_buf;
  SemaphoreHandle_t tx_mutex;

  ctrl_uart_diag_t diag;

  StackType_t task_stack[CTRL_UART_TASK_STACK / sizeof(StackType_t)];
  StaticTask_t task_tcb;
  TaskHandle_t task_h;
};

_Static_assert(sizeof(struct ctrl_uart_s) <= CTRL_UART_STORAGE_SIZE,
               "increase CTRL_UART_STORAGE_SIZE");

/* ---- Helpers ---- */

static void send_err_resp(ctrl_uart_t cu, const app_cmd_t *cmd,
                          app_proto_err_t err) {
  char buf[CTRL_UART_TX_RESP_MAX];
  int n = app_proto_serialize_err(cmd, err, buf, sizeof(buf));
  if (n > 0) {
    ctrl_uart_send(cu, (const uint8_t *)buf, (size_t)n);
  }
}

static void process_line(ctrl_uart_t cu, const char *line, size_t len) {
  cu->diag.rx_lines++;

  app_proto_msg_type_t mtype = app_proto_detect_type(line, len);
  if (mtype == APP_PROTO_MSG_EVT || mtype == APP_PROTO_MSG_RESP) {
    app_evt_t evt = {0};
    app_proto_err_t perr = app_proto_parse_evt(line, len, &evt);
    if (perr != APP_PROTO_OK) {
      cu->diag.rx_parse_err++;
      CTRL_LOGW("evt parse err: %s", app_proto_err_to_str(perr));
      return; /* NIE odsyłamy błędu do WROOM-a */
    }
    if (cu->cfg.on_evt) {
      cu->cfg.on_evt(cu->cfg.user_ctx, &evt);
    }
    return;
  }

  if (mtype == APP_PROTO_MSG_CMD) {
    app_cmd_t cmd = {0};
    app_proto_err_t perr =
        app_proto_parse_line(line, len, APP_CMD_ORIGIN_UART, -1, &cmd);
    if (perr != APP_PROTO_OK) {
      cu->diag.rx_parse_err++;
      CTRL_LOGW("cmd parse err: %s", app_proto_err_to_str(perr));
      send_err_resp(cu, &cmd, perr);
      return;
    }
    if (cu->cfg.on_cmd) {
      cu->cfg.on_cmd(cu->cfg.user_ctx, &cmd);
      cu->diag.cmd_sent_ok++;
    }
    /* Brak send_ok_resp() — na S3 odpowiedź wysyła unicast_reply() w app.c */
    return;
  }

  cu->diag.rx_parse_err++;
  CTRL_LOGW("unknown/invalid UART frame");
  /* NIE odsyłamy błędu — chroni przed pętlą echo z WROOM-em */
}

static void handle_rx_byte(ctrl_uart_t cu, uint8_t b) {
  if (b == '\n') {
    if (cu->rx_overflow) {
      cu->rx_overflow = false;
      cu->rx_len = 0;
      // send_err_resp(cu, NULL, APP_PROTO_ERR_BUF_TOO_SMALL);
      return;
    }

    size_t len = cu->rx_len;
    cu->rx_len = 0;

    if (len > 0 && cu->rx_line[len - 1] == '\r') {
      len--;
    }
    if (len == 0) {
      return;
    }

    process_line(cu, cu->rx_line, len);
    return;
  }

  if (cu->rx_overflow) {
    return;
  }

  if (cu->rx_len >= sizeof(cu->rx_line)) {
    cu->rx_overflow = true;
    cu->diag.rx_overflow++;
    CTRL_LOGW("RX line overflow (> %u B)", (unsigned)sizeof(cu->rx_line));
    return;
  }

  cu->rx_line[cu->rx_len++] = (char)b;
}

/* ---- UART task ---- */

static void ctrl_uart_task(void *arg) {
  ctrl_uart_t cu = (ctrl_uart_t)arg;
  uint8_t chunk[64];

  while (1) {
    uint8_t first = 0;
    size_t nread = 0;

    /* Czeka bez końca (0% CPU) do pojawienia się pierwszego bajtu w RX. */
    uart_err_t err = uart_read(cu->cfg.uart, &first, 1, &nread, UINT32_MAX);
    if (err != UART_OK || nread == 0) {
      CTRL_LOGW("uart_read err: %d", (int)err);
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    handle_rx_byte(cu, first);

    /* Doczytujemy paczkami wszystko, co zdążyło już trafić do ring buffera. */
    size_t avail = 0;
    while (uart_get_rx_buffered(cu->cfg.uart, &avail) == UART_OK && avail > 0) {
      size_t to_read = (avail < sizeof(chunk)) ? avail : sizeof(chunk);
      if (uart_read(cu->cfg.uart, chunk, to_read, &nread, 0) != UART_OK ||
          nread == 0) {
        break;
      }
      for (size_t i = 0; i < nread; i++) {
        handle_rx_byte(cu, chunk[i]);
      }
    }
  }
}

/* ---- Public API ---- */

ctrl_uart_err_t ctrl_uart_init(ctrl_uart_storage_handle_t *storage,
                               const ctrl_uart_cfg_t *cfg, ctrl_uart_t *out) {
  if (!storage || !cfg || !out || !cfg->uart || !(cfg->on_cmd || cfg->on_evt)) {
    return CTRL_UART_ERR_INVALID_ARG;
  }
  *out = NULL;

  struct ctrl_uart_s *cu = (struct ctrl_uart_s *)storage;
  memset(cu, 0, sizeof(*cu));
  cu->cfg = *cfg;

  cu->tx_mutex = xSemaphoreCreateMutexStatic(&cu->tx_mutex_buf);
  if (!cu->tx_mutex) {
    return CTRL_UART_ERR_NO_MEM;
  }

  cu->task_h = xTaskCreateStaticPinnedToCore(
      ctrl_uart_task, "ctrl_uart", CTRL_UART_TASK_STACK / sizeof(StackType_t),
      cu, CTRL_UART_TASK_PRIO, cu->task_stack, &cu->task_tcb,
      CTRL_UART_TASK_CORE);
  if (!cu->task_h) {
    vSemaphoreDelete(cu->tx_mutex);
    return CTRL_UART_ERR_NO_MEM;
  }

  CTRL_LOGI("ctrl_uart created. Storage used: %u / %u B",
            (unsigned)sizeof(struct ctrl_uart_s),
            (unsigned)CTRL_UART_STORAGE_SIZE);

  *out = cu;
  return CTRL_UART_OK;
}

ctrl_uart_err_t ctrl_uart_destroy(ctrl_uart_t cu) {
  (void)cu;
  return CTRL_UART_ERR_STATE;
}

ctrl_uart_err_t ctrl_uart_send(ctrl_uart_t cu, const uint8_t *data,
                               size_t len) {
  if (!cu || !data) {
    return CTRL_UART_ERR_INVALID_ARG;
  }
  if (len == 0) {
    return CTRL_UART_OK;
  }

  if (xSemaphoreTake(cu->tx_mutex, pdMS_TO_TICKS(CTRL_UART_TX_TIMEOUT_MS)) !=
      pdTRUE) {
    cu->diag.tx_err++;
    return CTRL_UART_ERR_TIMEOUT;
  }

  size_t written = 0;
  /* timeout_ms = 0: kolejkuje do TX ring buffera i nie blokuje caller-a. */
  uart_err_t err = uart_write(cu->cfg.uart, data, len, &written, 0);

  xSemaphoreGive(cu->tx_mutex);

  if (err != UART_OK || written != len) {
    cu->diag.tx_err++;
    return CTRL_UART_ERR_FAIL;
  }

  cu->diag.tx_frames++;
  return CTRL_UART_OK;
}

ctrl_uart_err_t ctrl_uart_get_diag(ctrl_uart_t cu, ctrl_uart_diag_t *out) {
  if (!cu || !out) {
    return CTRL_UART_ERR_INVALID_ARG;
  }
  *out = cu->diag;
  return CTRL_UART_OK;
}

ctrl_uart_err_t ctrl_uart_reset_diag(ctrl_uart_t cu) {
  if (!cu) {
    return CTRL_UART_ERR_INVALID_ARG;
  }
  memset(&cu->diag, 0, sizeof(cu->diag));
  return CTRL_UART_OK;
}

const char *ctrl_uart_err_to_str(ctrl_uart_err_t err) {
  switch (err) {
  case CTRL_UART_OK:
    return "ok";
  case CTRL_UART_ERR_INVALID_ARG:
    return "invalid_arg";
  case CTRL_UART_ERR_NO_MEM:
    return "no_mem";
  case CTRL_UART_ERR_TIMEOUT:
    return "timeout";
  case CTRL_UART_ERR_STATE:
    return "invalid_state";
  case CTRL_UART_ERR_FAIL:
    return "fail";
  default:
    return "unknown_err";
  }
}
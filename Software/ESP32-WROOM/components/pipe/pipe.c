/**
 * @file pipe.c
 * @brief Audio pipeline (BT PCM -> I2S TX).
 *
 * Architektura:
 * - 1 task pipeline (PIPE_TASK_CORE, PIPE_TASK_PRIO) realizuje:
 *     1. odbiór komend z cmd_q (play/stop/system_*)
 *     2. maszyna stanów: INIT -> IDLE -> BUFFERING -> RUNNING -> STOPPED
 *     3. drenaż buf_pcm -> ai2s_write (zero-copy acquire/release)
 * - pipe_on_a2dp_data_cb (kontekst stosu BT) jest producentem do buf_pcm.
 *   Jest NIEBLOKUJĄCY, zero logów, zero malloc — tylko abuf_write().
 *
 * Własność zasobów:
 * - buf_pcm i i2s_tx są tworzone przez main i NIE są zwalniane przez pipe.
 * - pipe_init waliduje tylko ich obecność, pipe_destroy ich nie niszczy.
 *
 * Volume:
 * - celowo poza pipe (decyzja APP). BT sink nie potrzebuje lokalnego
 *   software volume, bo głośność jest po stronie telefonu / S3 / DAC.
 *
 * PAUSE vs STOP:
 * - dla BT sink są funkcjonalnie identyczne (nie ma lokalnego stanu
 *   do zachowania). pipe_cmd_pause() robi to samo co pipe_cmd_stop().
 */

#include "pipe.h"
#include "abuf.h"
#include "ai2s.h"
#include "pipe_config.h"

#include <stdatomic.h>
#include <string.h>

/* ====================================================================
 * Prywatne typy
 * ==================================================================== */

typedef enum {
  PIPE_CMD_PLAY = 0,
  PIPE_CMD_PAUSE,
  PIPE_CMD_STOP,
  PIPE_CMD_SYSTEM_START,
  PIPE_CMD_SYSTEM_STOP,
} pipe_cmd_id_t;

typedef struct {
  pipe_cmd_id_t id;
  pipe_format_t format; /* dla PLAY */
} pipe_cmd_t;

struct pipe_s {
  pipe_cfg_t cfg;

  /* Zasoby pożyczone od main (nie są własnością pipe) */
  ai2s_t i2s_tx;
  abuf_t buf_pcm;
  size_t prebuf_bytes;

  /* Aktualny format */
  pipe_format_t format;
  bool format_valid;

  /* Task */
  StaticTask_t task_tcb;
  StackType_t task_stack[PIPE_TASK_STACK / sizeof(StackType_t)];
  TaskHandle_t task_h;

  /* Kolejka komend */
  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[PIPE_CMD_QUEUE_LEN * sizeof(pipe_cmd_t)];
  QueueHandle_t cmd_q;

  /* Stan */
  _Atomic pipe_state_t state;
  _Atomic bool shutdown_req;
  _Atomic bool task_exited;
};

_Static_assert(sizeof(struct pipe_s) <= PIPE_STORAGE_SIZE,
               "increase PIPE_STORAGE_SIZE");

/* Tunables */
#define PIPE_TASK_WAIT_MS 20U       /* timeout w BUFFERING/RUNNING */
#define PIPE_TASK_IDLE_WAIT_MS 100U /* timeout w INIT/IDLE/STOPPED/ERROR */

#define PIPE_DRAIN_MAX_ITERS 8U
#define PIPE_DRAIN_CHUNK_BYTES 4096U

/* ====================================================================
 * Helpers
 * ==================================================================== */

static void emit_state_changed(pipe_t p, pipe_state_t new) {
  if (p->cfg.on_evt) {
    pipe_evt_t evt = {
        .id = PIPE_EVT_STATE_CHANGED,
        .args.state = new,
    };
    p->cfg.on_evt(p->cfg.user_ctx, &evt);
  }
}

static void emit_format_changed(pipe_t p, const pipe_format_t *fmt) {
  if (p->cfg.on_evt) {
    pipe_evt_t evt = {
        .id = PIPE_EVT_FORMAT_CHANGED,
        .args.format = *fmt,
    };
    p->cfg.on_evt(p->cfg.user_ctx, &evt);
  }
}

static void emit_error(pipe_t p, pipe_err_code_t code) {
  if (p->cfg.on_evt) {
    pipe_evt_t evt = {
        .id = PIPE_EVT_ERROR,
        .args.err = code,
    };
    p->cfg.on_evt(p->cfg.user_ctx, &evt);
  }
}

static void set_state(pipe_t p, pipe_state_t new) {
  pipe_state_t old = atomic_exchange(&p->state, new);
  if (old != new) {
    PIPE_LOGI("state: %s -> %s", pipe_state_to_str(old),
              pipe_state_to_str(new));
    emit_state_changed(p, new);
  }
}

static uint8_t format_frame_size(const pipe_format_t *fmt) {
  uint8_t container_bytes = (fmt->bits == 16) ? 2 : 4;
  return (uint8_t)(container_bytes * fmt->channels);
}

static bool format_equal(const pipe_format_t *a, const pipe_format_t *b) {
  return a->sample_rate == b->sample_rate && a->bits == b->bits &&
         a->channels == b->channels;
}

static bool format_is_valid(const pipe_format_t *fmt) {
  if (fmt->sample_rate == 0)
    return false;
  if (fmt->channels != 1 && fmt->channels != 2)
    return false;
  if (fmt->bits != 16 && fmt->bits != 24 && fmt->bits != 32)
    return false;
  return true;
}

static void disable_i2s_if_enabled(pipe_t p) {
  ai2s_diag_t idiag = {0};
  if (ai2s_get_diag(p->i2s_tx, &idiag) == AI2S_OK && idiag.is_enabled) {
    ai2s_disable(p->i2s_tx);
  }
}

/* ====================================================================
 * Command handlers (wywoływane z pipe_task)
 * ==================================================================== */

static void handle_cmd_play(pipe_t p, const pipe_format_t *fmt) {
  if (!format_is_valid(fmt)) {
    PIPE_LOGE("invalid format: %lu Hz %u ch %u bit",
              (unsigned long)fmt->sample_rate, fmt->channels, fmt->bits);
    emit_error(p, PIPE_ERR_CODE_FAIL);
    return;
  }

  pipe_state_t cur = atomic_load(&p->state);
  if (cur == PIPE_STATE_INIT) {
    PIPE_LOGE("play before system_start");
    emit_error(p, PIPE_ERR_CODE_FAIL);
    return;
  }

  /* Jeśli już gramy ten sam format — no-op (unikamy restartu/przerwy) */
  if ((cur == PIPE_STATE_BUFFERING || cur == PIPE_STATE_RUNNING) &&
      p->format_valid && format_equal(&p->format, fmt)) {
    PIPE_LOGI("play: already playing same format, ignoring");
    return;
  }

  /* Zatrzymaj I2S (reconfig/reinit wymaga wyłączonego kanału) */
  disable_i2s_if_enabled(p);

  /* Wycisz producenta (callback BT) — silent, żeby nie emitować
   * fałszywego STOPPED przed BUFFERING */
  if (cur == PIPE_STATE_RUNNING || cur == PIPE_STATE_BUFFERING) {
    atomic_store_explicit(&p->state, PIPE_STATE_STOPPED, memory_order_release);
    /* Daj szansę ewentualnemu callbackowi w locie dokończyć abuf_write */
    vTaskDelay(1);
  }

  /* Reconfig I2S + reinit abuf gdy format się zmienił */
  bool need_reconfig = !p->format_valid || !format_equal(&p->format, fmt);
  if (need_reconfig) {
    ai2s_audio_cfg_t i2s_cfg = {
        .rate = fmt->sample_rate,
        .bits = fmt->bits,
        .mode = fmt->channels,
        .frame_size = format_frame_size(fmt),
    };

    if (ai2s_reconfig(p->i2s_tx, &i2s_cfg) != AI2S_OK) {
      PIPE_LOGE("ai2s_reconfig failed");
      set_state(p, PIPE_STATE_ERROR);
      emit_error(p, PIPE_ERR_CODE_FAIL);
      return;
    }

    /* Zachowaj pojemność w bajtach, zmień frame_size */
    size_t cap_bytes = 0;
    abuf_capacity(p->buf_pcm, &cap_bytes);
    abuf_cfg_t abuf_cfg = {
        .mem = ABUF_MEM_INTERNAL, /* nie używane w reinit, ale musi być */
        .capacity_bytes = (uint32_t)cap_bytes,
        .frame_size = i2s_cfg.frame_size,
    };
    if (abuf_reinit(p->buf_pcm, &abuf_cfg) != ABUF_OK) {
      PIPE_LOGE("abuf_reinit failed");
      set_state(p, PIPE_STATE_ERROR);
      emit_error(p, PIPE_ERR_CODE_FAIL);
      return;
    }

    p->format = *fmt;
    p->format_valid = true;
    emit_format_changed(p, fmt);
  } else {
    /* Ten sam format — flush resztek ze starej sesji */
    abuf_flush(p->buf_pcm);
  }

  set_state(p, PIPE_STATE_BUFFERING);
}

static void handle_cmd_stop(pipe_t p) {
  pipe_state_t cur = atomic_load(&p->state);
  if (cur == PIPE_STATE_IDLE || cur == PIPE_STATE_STOPPED) {
    return; /* już zatrzymane */
  }
  if (cur == PIPE_STATE_INIT) {
    return; /* nie wystartowany — nie ma czego zatrzymywać */
  }

  disable_i2s_if_enabled(p);
  /* Uwaga: nie flushujemy tutaj — callback BT wciąż może pisać.
   * Flush robimy dopiero w handle_cmd_play (przy ponownym PLAY),
   * wtedy gdy stan jest już STOPPED/IDLE i callback na pewno dropuje. */
  set_state(p, PIPE_STATE_STOPPED);
}

static void handle_cmd_system_start(pipe_t p) {
  pipe_state_t cur = atomic_load(&p->state);
  if (cur == PIPE_STATE_INIT || cur == PIPE_STATE_ERROR) {
    set_state(p, PIPE_STATE_IDLE);
  }
}

static void handle_cmd_system_stop(pipe_t p) {
  pipe_state_t cur = atomic_load(&p->state);
  if (cur == PIPE_STATE_INIT) {
    return; /* nie wystartowany */
  }

  disable_i2s_if_enabled(p);
  set_state(p, PIPE_STATE_IDLE);
}

static void handle_cmd(pipe_t p, const pipe_cmd_t *cmd) {
  switch (cmd->id) {
  case PIPE_CMD_PLAY:
    handle_cmd_play(p, &cmd->format);
    break;
  case PIPE_CMD_PAUSE:
  case PIPE_CMD_STOP:
    handle_cmd_stop(p);
    break;
  case PIPE_CMD_SYSTEM_START:
    handle_cmd_system_start(p);
    break;
  case PIPE_CMD_SYSTEM_STOP:
    handle_cmd_system_stop(p);
    break;
  default:
    PIPE_LOGW("unknown cmd: %d", (int)cmd->id);
    break;
  }
}

/* ====================================================================
 * Task main
 * ==================================================================== */

static void pipe_task(void *arg) {
  pipe_t p = (pipe_t)arg;

  while (!atomic_load_explicit(&p->shutdown_req, memory_order_acquire)) {
    /* 1. Wszystkie oczekujące komendy (non-blocking) */
    pipe_cmd_t cmd;
    while (xQueueReceive(p->cmd_q, &cmd, 0) == pdTRUE) {
      handle_cmd(p, &cmd);
    }

    if (atomic_load_explicit(&p->shutdown_req, memory_order_acquire)) {
      break;
    }

    /* 2. Maszyna stanów */
    pipe_state_t state = atomic_load_explicit(&p->state, memory_order_acquire);

    switch (state) {
    case PIPE_STATE_BUFFERING: {
      size_t fill = 0;
      abuf_fill(p->buf_pcm, &fill);

      if (fill >= p->prebuf_bytes) {
        if (ai2s_enable(p->i2s_tx) == AI2S_OK) {
          set_state(p, PIPE_STATE_RUNNING);
          continue; /* od razu wchodzimy w drenaż */
        } else {
          PIPE_LOGE("ai2s_enable failed");
          set_state(p, PIPE_STATE_ERROR);
          emit_error(p, PIPE_ERR_CODE_FAIL);
          continue;
        }
      }

      /* Za mało danych — czekaj na dane (polling) lub komendę */
      if (xQueueReceive(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_TASK_WAIT_MS)) ==
          pdTRUE) {
        handle_cmd(p, &cmd);
      }
      break;
    }

    case PIPE_STATE_RUNNING: {
      bool drained = false;

      for (uint32_t i = 0; i < PIPE_DRAIN_MAX_ITERS; i++) {
        /* Sprawdź komendy między chunkami (BT stop bez 180ms zwłoki) */
        if (xQueueReceive(p->cmd_q, &cmd, 0) == pdTRUE) {
          handle_cmd(p, &cmd);
          if (atomic_load_explicit(&p->state, memory_order_acquire) !=
              PIPE_STATE_RUNNING) {
            break;
          }
        }

        void *ptr = NULL;
        size_t acq = 0;
        if (abuf_read_acquire(p->buf_pcm, &ptr, PIPE_DRAIN_CHUNK_BYTES, &acq) !=
                ABUF_OK ||
            acq == 0) {
          break; /* bufor pusty */
        }

        size_t written = 0;
        ai2s_err_t err = ai2s_write(p->i2s_tx, ptr, acq, &written);
        abuf_read_release(p->buf_pcm, (err == AI2S_OK) ? written : 0);

        if (err != AI2S_OK) {
          PIPE_LOGE("ai2s_write failed: %s", ai2s_err_to_str(err));
          /* Zostajemy w RUNNING — może to być chwilowe */
          break;
        }
        drained = true;
      }

      if (!drained && atomic_load_explicit(&p->state, memory_order_acquire) ==
                          PIPE_STATE_RUNNING) {
        /* Underrun — czekaj na dane lub komendę */
        if (xQueueReceive(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_TASK_WAIT_MS)) ==
            pdTRUE) {
          handle_cmd(p, &cmd);
        }
      }
      break;
    }

    default: {
      /* INIT, IDLE, STOPPED, ERROR — czekaj na komendę */
      if (xQueueReceive(p->cmd_q, &cmd,
                        pdMS_TO_TICKS(PIPE_TASK_IDLE_WAIT_MS)) == pdTRUE) {
        handle_cmd(p, &cmd);
      }
      break;
    }
    }
  }

  /* Cleanup przed wyjściem */
  disable_i2s_if_enabled(p);

  atomic_store_explicit(&p->task_exited, true, memory_order_release);
  vTaskDelete(NULL);
}

/* ====================================================================
 * API
 * ==================================================================== */

pipe_err_t pipe_init(pipe_handle_storage_t *storage, const pipe_cfg_t *cfg,
                     pipe_t *out) {
  if (!storage || !cfg || !out) {
    return PIPE_ERR_INVALID_ARG;
  }
  if (!cfg->i2s_tx || !cfg->buf_pcm) {
    return PIPE_ERR_INVALID_ARG;
  }

  /* prebuf musi być < pojemność abuf (żeby dało się go osiągnąć) */
  size_t cap_bytes = 0;
  if (abuf_capacity(cfg->buf_pcm, &cap_bytes) != ABUF_OK) {
    return PIPE_ERR_INVALID_ARG;
  }
  if (cfg->prebuf_bytes >= cap_bytes) {
    PIPE_LOGE("prebuf_bytes (%u) >= buf capacity (%u)",
              (unsigned)cfg->prebuf_bytes, (unsigned)cap_bytes);
    return PIPE_ERR_INVALID_ARG;
  }

  memset(storage, 0, sizeof(*storage));
  pipe_t p = (pipe_t)storage;
  p->cfg = *cfg;
  p->i2s_tx = cfg->i2s_tx;
  p->buf_pcm = cfg->buf_pcm;
  p->prebuf_bytes = cfg->prebuf_bytes;

  atomic_init(&p->state, PIPE_STATE_INIT);
  atomic_init(&p->shutdown_req, false);
  atomic_init(&p->task_exited, false);

  p->cmd_q = xQueueCreateStatic(PIPE_CMD_QUEUE_LEN, sizeof(pipe_cmd_t),
                                p->cmd_q_storage, &p->cmd_q_buf);
  if (!p->cmd_q) {
    return PIPE_ERR_NO_MEM;
  }

  p->task_h = xTaskCreateStaticPinnedToCore(
      pipe_task, "pipe_task", PIPE_TASK_STACK / sizeof(StackType_t), p,
      PIPE_TASK_PRIO, p->task_stack, &p->task_tcb, PIPE_TASK_CORE);
  if (!p->task_h) {
    vQueueDelete(p->cmd_q);
    p->cmd_q = NULL;
    return PIPE_ERR_NO_MEM;
  }

  PIPE_LOGI("pipe created. Storage used: %u B of %u B",
            (unsigned)sizeof(struct pipe_s), PIPE_STORAGE_SIZE);

  *out = p;
  return PIPE_OK;
}

pipe_err_t pipe_destroy(pipe_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }

  atomic_store_explicit(&p->shutdown_req, true, memory_order_release);

  /* Czekaj aż task wyjdzie (max 1s) */
  uint32_t waited = 0;
  while (!atomic_load_explicit(&p->task_exited, memory_order_acquire)) {
    if (waited > 1000) {
      PIPE_LOGE("task did not exit within 1s");
      return PIPE_ERR_TIMEOUT;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    waited += 10;
  }

  /* Daj chwilę na dokończenie vTaskDelete(NULL) */
  vTaskDelay(pdMS_TO_TICKS(10));

  if (p->cmd_q) {
    vQueueDelete(p->cmd_q);
    p->cmd_q = NULL;
  }

  /* NIE niszczymy i2s_tx ani buf_pcm — należą do main */
  return PIPE_OK;
}

pipe_err_t pipe_system_start(pipe_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }
  pipe_cmd_t cmd = {.id = PIPE_CMD_SYSTEM_START};
  if (xQueueSend(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }
  return PIPE_OK;
}

pipe_err_t pipe_system_stop(pipe_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }
  pipe_cmd_t cmd = {.id = PIPE_CMD_SYSTEM_STOP};
  if (xQueueSend(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }
  return PIPE_OK;
}

pipe_err_t pipe_cmd_play(pipe_t p, const pipe_format_t *cfg) {
  if (!p || !cfg) {
    return PIPE_ERR_INVALID_ARG;
  }
  if (!format_is_valid(cfg)) {
    return PIPE_ERR_INVALID_ARG;
  }
  if (atomic_load(&p->state) == PIPE_STATE_INIT) {
    return PIPE_ERR_STATE; /* trzeba najpierw pipe_system_start */
  }

  pipe_cmd_t cmd = {
      .id = PIPE_CMD_PLAY,
      .format = *cfg,
  };
  if (xQueueSend(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }
  return PIPE_OK;
}

pipe_err_t pipe_cmd_pause(pipe_t p) {
  /* Dla BT sink pause == stop (brak lokalnego stanu do zachowania) */
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }
  pipe_cmd_t cmd = {.id = PIPE_CMD_PAUSE};
  if (xQueueSend(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }
  return PIPE_OK;
}

pipe_err_t pipe_cmd_stop(pipe_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }
  pipe_cmd_t cmd = {.id = PIPE_CMD_STOP};
  if (xQueueSend(p->cmd_q, &cmd, pdMS_TO_TICKS(PIPE_API_CMD_TIMEOUT_MS)) !=
      pdTRUE) {
    return PIPE_ERR_TIMEOUT;
  }
  return PIPE_OK;
}

pipe_err_t pipe_get_state(pipe_t p, pipe_state_t *out) {
  if (!p || !out) {
    return PIPE_ERR_INVALID_ARG;
  }
  *out = atomic_load_explicit(&p->state, memory_order_acquire);
  return PIPE_OK;
}

pipe_err_t pipe_get_diag(pipe_t p, pipe_diag_t *out) {
  if (!p || !out) {
    return PIPE_ERR_INVALID_ARG;
  }
  memset(out, 0, sizeof(*out));
  abuf_get_diag(p->buf_pcm, &out->buf_pcm_diag);
  ai2s_get_diag(p->i2s_tx, &out->i2s_tx_diag);
  out->state = atomic_load_explicit(&p->state, memory_order_acquire);
  return PIPE_OK;
}

pipe_err_t pipe_reset_diag(pipe_t p) {
  if (!p) {
    return PIPE_ERR_INVALID_ARG;
  }
  abuf_reset_diag(p->buf_pcm);
  ai2s_reset_diag(p->i2s_tx);
  return PIPE_OK;
}

const char *pipe_err_to_str(pipe_err_t err) {
  switch (err) {
  case PIPE_OK:
    return "OK";
  case PIPE_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case PIPE_ERR_NO_MEM:
    return "NO_MEM";
  case PIPE_ERR_STATE:
    return "STATE";
  case PIPE_ERR_TIMEOUT:
    return "TIMEOUT";
  case PIPE_ERR_FAIL:
    return "FAIL";
  default:
    return "UNKNOWN";
  }
}

const char *pipe_state_to_str(pipe_state_t state) {
  switch (state) {
  case PIPE_STATE_INIT:
    return "INIT";
  case PIPE_STATE_IDLE:
    return "IDLE";
  case PIPE_STATE_STOPPED:
    return "STOPPED";
  case PIPE_STATE_PAUSED:
    return "PAUSED";
  case PIPE_STATE_BUFFERING:
    return "BUFFERING";
  case PIPE_STATE_RUNNING:
    return "RUNNING";
  case PIPE_STATE_ERROR:
    return "ERROR";
  default:
    return "?";
  }
}

/* ====================================================================
 * BT callback — kontekst stosu BT, MUSI być nieblokujący
 * ==================================================================== */

void pipe_on_a2dp_data_cb(void *ctx, const uint8_t *data, uint32_t len) {
  if (!ctx || !data || len == 0) {
    return;
  }
  pipe_t p = (pipe_t)ctx;

  /* Akceptuj tylko gdy BUFFERING lub RUNNING.
   * Acquire pairing z release w set_state (exchange = acq_rel).
   * Uwaga: między check a abuf_write jest mikro-wyścig z ewentualnym
   * stop/reconfig — w najgorszym razie kilka ramek śmieci zamiast
   * pełnego audio, ale bez korupcji indeksów (SPSC). */
  pipe_state_t state = atomic_load_explicit(&p->state, memory_order_acquire);
  if (state != PIPE_STATE_BUFFERING && state != PIPE_STATE_RUNNING) {
    return;
  }

  /* Nieblokujący zapis (wariant memcpy w abuf). Jeśli pełny,
   * abuf sam inkrementuje fr_overrun i przyjmie część. */
  size_t written = 0;
  abuf_write(p->buf_pcm, data, len, &written);
  /* not checking written < len — abuf tracks overruns internally */
}
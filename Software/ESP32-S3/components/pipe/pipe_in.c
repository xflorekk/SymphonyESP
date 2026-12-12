/**
 * @file pipe_in.c
 * @brief Etap IN potoku audio (pobieranie danych ze źródła zero-copy do abuf).
 */

#include "pipe_priv.h"

/* ====================================================================
 * 1. API sterujące etapem IN (wywoływane przez CTRL)
 * ==================================================================== */

void pipe_in_start(pipe_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_IN_ACK_STOP);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_IN_RUN);
}

void pipe_in_stop_req(pipe_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_IN_RUN);
}

/* ====================================================================
 * 2. Główna pętla taska IN (CPU 0 — współdzielone ze stosem Wi-Fi/LwIP)
 * ==================================================================== */

void pipe_in_task(void *arg) {
  pipe_t p = (pipe_t)arg;
  size_t prebuf_accum = 0;

  while (true) {
    EventBits_t bits = xEventGroupGetBits(p->stage_eg);

    /* 1. Trwałe zakończenie pracy przy pipe_destroy() */
    if ((bits & PIPE_BIT_SHUTDOWN) != 0U) {
      break;
    }

    /* 2. Parkowanie, gdy etap nie jest uruchomiony */
    if ((bits & PIPE_BIT_IN_RUN) == 0U) {
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_IN_ACK_STOP);
      xEventGroupWaitBits(p->stage_eg, PIPE_BIT_IN_RUN | PIPE_BIT_SHUTDOWN,
                          pdFALSE, pdFALSE, portMAX_DELAY);
      if (!atomic_load(&p->prebuf_ready)) {
        prebuf_accum = 0;
      }
      continue;
    }

    /* Wybór bufora docelowego: strumień skompresowany -> buf_cmp,
     * strumień surowy PCM (np. I2S DIN) -> prosto do buf_pcm */
    abuf_t target_buf = p->cur_src.is_raw_pcm ? p->buf_pcm : p->buf_cmp;

    /* 3. Rezerwacja okna zapisu zero-copy w PSRAM */
    void *wptr = NULL;
    size_t wacq = 0;
    abuf_err_t aerr =
        abuf_write_acquire(target_buf, &wptr, PIPE_IN_CHUNK_BYTES, &wacq);

    if (aerr != ABUF_OK || wacq == 0U) {
      abuf_wait_space(target_buf, PIPE_WAIT_TIMEOUT_MS);
      continue;
    }

    /* 4. Odczyt ze źródła bezpośrednio pod wskaźnik wptr */
    size_t bytes_read = 0;
    bool eos = false;
    bool ok = (p->cur_src.ops && p->cur_src.ops->read)
                  ? p->cur_src.ops->read(p->cur_src.ctx, wptr, wacq,
                                         &bytes_read, &eos)
                  : false;

    if (!ok) {
      abuf_write_commit(target_buf, 0U);
      bool was_running =
          ((xEventGroupGetBits(p->stage_eg) & PIPE_BIT_IN_RUN) != 0U);
      xEventGroupClearBits(p->stage_eg, PIPE_BIT_IN_RUN);
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_IN_ACK_STOP);

      if (was_running) {
        PIPE_LOGE("Source '%s' read error",
                  p->cur_src.name ? p->cur_src.name : "unnamed");
        if (p->on_stage_evt) {
          pipe_stage_evt_t evt = {
              .type = PIPE_STAGE_EVT_SRC_ERROR,
              .err = PIPE_ERR_FAIL,
          };
          p->on_stage_evt(p, &evt);
        }
      }
      continue;
    }

    if (bytes_read > wacq) {
      PIPE_LOGW("Source returned %u B > acquired %u B, clamping",
                (unsigned)bytes_read, (unsigned)wacq);
      bytes_read = wacq;
    }

    /* Flaga input_eos musi być widoczna przed zatwierdzeniem ostatnich bajtów
     * (memory_order_release w abuf_write_commit) */
    if (eos) {
      atomic_store(&p->input_eos, true);
    }

    abuf_write_commit(target_buf, bytes_read);
    prebuf_accum += bytes_read;

    /* 5. Sprawdzenie progu pre-bufferingu (lub krótkiego pliku z wczesnym EOS)
     */
    if (!atomic_load(&p->prebuf_ready)) {
      size_t cap = p->cur_src.is_raw_pcm ? p->pcm_buf_bytes : p->cmp_buf_bytes;
      size_t target_prebuf =
          (p->prebuffer_bytes < cap) ? p->prebuffer_bytes : (cap / 2U);

      if (prebuf_accum >= target_prebuf || eos) {
        atomic_store(&p->prebuf_ready, true);
        if (p->on_stage_evt) {
          pipe_stage_evt_t evt = {.type = PIPE_STAGE_EVT_PREBUF_DONE};
          p->on_stage_evt(p, &evt);
        }
      }
    }

    /* 6. Obsługa końca strumienia (EOS) lub oddanie czasu innym taskom */
    if (eos) {
      xEventGroupClearBits(p->stage_eg, PIPE_BIT_IN_RUN);
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_IN_ACK_STOP);
    } else if (bytes_read == 0U) {
      vTaskDelay(pdMS_TO_TICKS(PIPE_WAIT_TIMEOUT_MS));
    } else {
      taskYIELD();
    }
  }

  xEventGroupSetBits(p->stage_eg, PIPE_BIT_IN_ACK_EXIT);
  vTaskDelete(NULL);
}
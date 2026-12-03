/**
 * @file pipeline_out.c
 * @brief Etap OUT potoku audio (buf_pcm -> ai2s_write), obsługa zmiany formatu
 *        oraz zbiorcze operacje synchronizacji etapów IN / DEC / OUT.
 */

#include "pipeline_priv.h"
#include <string.h>

/* ====================================================================
 * 1. API sterujące etapem OUT oraz operacje zbiorcze (wywoływane przez CTRL)
 * ==================================================================== */

void pipe_out_start(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_ACK_STOP);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_RUN);
}

void pipe_out_stop_req(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_RUN);
}

bool pipe_stages_stop_all(pipeline_t p, uint32_t timeout_ms) {
  if (!p || !p->stage_eg) {
    return false;
  }

  pipe_in_stop_req(p);
  pipe_dec_stop_req(p);
  pipe_out_stop_req(p);

  EventBits_t bits =
      xEventGroupWaitBits(p->stage_eg, PIPE_BITS_ALL_STOPPED, pdFALSE, pdTRUE,
                          pdMS_TO_TICKS(timeout_ms));

  return ((bits & PIPE_BITS_ALL_STOPPED) == PIPE_BITS_ALL_STOPPED);
}

bool pipe_stages_shutdown(pipeline_t p, uint32_t timeout_ms) {
  if (!p || !p->stage_eg) {
    return false;
  }

  xEventGroupClearBits(p->stage_eg,
                       PIPE_BIT_IN_RUN | PIPE_BIT_DEC_RUN | PIPE_BIT_OUT_RUN);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_SHUTDOWN);

  if (p->fmt_ack_sem) {
    xSemaphoreGive(p->fmt_ack_sem);
  }

  EventBits_t bits =
      xEventGroupWaitBits(p->stage_eg, PIPE_BITS_ALL_EXITED, pdFALSE, pdTRUE,
                          pdMS_TO_TICKS(timeout_ms));

  return ((bits & PIPE_BITS_ALL_EXITED) == PIPE_BITS_ALL_EXITED);
}

/* ====================================================================
 * 2. Obsługa zmiany formatu po opróżnieniu starego buf_pcm
 * ==================================================================== */

static void apply_pending_format_change(pipeline_t p) {
  adec_info_t new_info = p->pending_fmt_info;
  size_t first_bytes = p->pending_fmt_bytes;

  uint8_t container_bytes = (new_info.bits == 16U) ? 2U : 4U;
  ai2s_audio_cfg_t new_i2s_cfg = {
      .rate = new_info.sample_rate,
      .bits = new_info.bits,
      .mode = new_info.channels,
      .frame_size = (uint8_t)(container_bytes * new_info.channels),
  };

  bool ok = false;
  do {
    abuf_cfg_t pcm_bcfg = {
        .mem = ABUF_MEM_PSRAM,
        .capacity_bytes = p->pcm_buf_bytes,
        .frame_size = new_i2s_cfg.frame_size,
    };
    if (abuf_reinit(p->buf_pcm, &pcm_bcfg) != ABUF_OK) {
      PIPE_LOGE("buf_pcm reinit failed (%u Hz, %u ch, %u bit)",
                (unsigned)new_info.sample_rate, new_info.channels,
                new_info.bits);
      break;
    }

    ai2s_diag_t idiag = {0};
    ai2s_get_diag(p->i2s_tx, &idiag);
    if (idiag.is_enabled) {
      ai2s_err_t derr = ai2s_disable(p->i2s_tx);
      if (derr != AI2S_OK) {
        PIPE_LOGE("ai2s_disable failed: %s", ai2s_err_to_str(derr));
        break;
      }
    }

    ai2s_err_t rerr = ai2s_reconfig(p->i2s_tx, &new_i2s_cfg);
    if (rerr != AI2S_OK) {
      PIPE_LOGE("ai2s_reconfig failed (%u Hz, %u ch, %u bit): %s",
                (unsigned)new_info.sample_rate, new_info.channels,
                new_info.bits, ai2s_err_to_str(rerr));
      break;
    }

    ai2s_err_t eerr = ai2s_enable(p->i2s_tx);
    if (eerr != AI2S_OK) {
      PIPE_LOGE("ai2s_enable failed: %s", ai2s_err_to_str(eerr));
      break;
    }

    if (first_bytes > 0U) {
      void *new_wptr = NULL;
      size_t new_wacq = 0;
      if (abuf_write_acquire(p->buf_pcm, &new_wptr, first_bytes, &new_wacq) !=
              ABUF_OK ||
          new_wacq < first_bytes) {
        PIPE_LOGE("Failed to commit initial frame after buf_pcm reinit");
        break;
      }
      memcpy(new_wptr, p->fmt_pcm_buf, first_bytes);
      abuf_write_commit(p->buf_pcm, first_bytes);
    }

    ok = true;
  } while (false);

  p->pending_fmt_ok = ok;
  atomic_store_explicit(&p->fmt_change_pending, false, memory_order_release);
  xSemaphoreGive(p->fmt_ack_sem);

  if (ok && p->on_stage_evt) {
    pipe_stage_evt_t evt = {
        .type = PIPE_STAGE_EVT_FORMAT_CHANGED,
        .info = new_info,
    };
    p->on_stage_evt(p, &evt);
  }
}

/* ====================================================================
 * 3. Główna pętla taska OUT (CPU 1, najwyższy priorytet)
 * ==================================================================== */

void pipe_out_task(void *arg) {
  pipeline_t p = (pipeline_t)arg;

  while (true) {
    EventBits_t bits = xEventGroupGetBits(p->stage_eg);

    /* 1. Trwałe zakończenie pracy przy pipeline_destroy() */
    if ((bits & PIPE_BIT_SHUTDOWN) != 0U) {
      break;
    }

    /* 2. Parkowanie, gdy etap nie jest uruchomiony */
    if ((bits & PIPE_BIT_OUT_RUN) == 0U) {
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_ACK_STOP);
      xEventGroupWaitBits(p->stage_eg, PIPE_BIT_OUT_RUN | PIPE_BIT_SHUTDOWN,
                          pdFALSE, pdFALSE, portMAX_DELAY);
      continue;
    }

    /* 3. Pobranie ciągłego bloku próbek PCM zero-copy z buf_pcm */
    void *rptr = NULL;
    size_t racq = 0;
    abuf_err_t aerr = abuf_read_acquire(p->buf_pcm, &rptr, 1024U, &racq);

    if (aerr == ABUF_OK && racq > 0U) {
      size_t written = 0;
      ai2s_err_t ierr = ai2s_write(p->i2s_tx, rptr, racq, &written);
      abuf_read_release(p->buf_pcm, (ierr == AI2S_OK) ? written : 0U);

      if (ierr != AI2S_OK) {
        if ((xEventGroupGetBits(p->stage_eg) & PIPE_BIT_OUT_RUN) != 0U) {
          PIPE_LOGE("ai2s_write failed: %s (racq=%u, written=%u)",
                    ai2s_err_to_str(ierr), (unsigned)racq, (unsigned)written);
          vTaskDelay(pdMS_TO_TICKS(PIPE_WAIT_TIMEOUT_MS));
        }
      }
      continue;
    }

    /* 4. Bufor PCM pusty — obsługa oczekującej zmiany formatu z etapu DEC */
    if (atomic_load_explicit(&p->fmt_change_pending, memory_order_acquire)) {
      apply_pending_format_change(p);
      continue;
    }

    /* 5. Sprawdzenie końca strumienia (EOS) lub underrun */
    bool stream_eos = p->cur_src.is_raw_pcm ? atomic_load(&p->input_eos)
                                            : atomic_load(&p->decode_eos);
    if (stream_eos) {
      if (abuf_read_acquire(p->buf_pcm, &rptr, PIPE_MAX_PCM_FRAME_BYTES,
                            &racq) == ABUF_OK &&
          racq > 0U) {
        size_t written = 0;
        ai2s_err_t ierr = ai2s_write(p->i2s_tx, rptr, racq, &written);
        abuf_read_release(p->buf_pcm, (ierr == AI2S_OK) ? written : 0U);
        continue;
      }

      xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_RUN);
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_ACK_STOP);

      if (p->on_stage_evt) {
        pipe_stage_evt_t evt = {.type = PIPE_STAGE_EVT_PLAYBACK_DONE};
        p->on_stage_evt(p, &evt);
      }
      continue;
    }

    atomic_fetch_add(&p->pcm_underruns, 1U);
    abuf_wait_data(p->buf_pcm, PIPE_WAIT_TIMEOUT_MS);
    vTaskDelay(1);
  }

  xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_ACK_EXIT);
  vTaskDelete(NULL);
}
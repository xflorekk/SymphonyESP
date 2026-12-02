/**
 * @file pipeline_out.c
 * @brief Etap OUT potoku audio (buf_pcm -> ai2s_write) oraz zbiorcze operacje
 *        synchronizacji etapów IN / DEC / OUT.
 */

#include "pipeline_priv.h"

/* ====================================================================
 * 1. API sterujące etapem OUT oraz operacje zbiorcze (wywoływane przez
 * CTRL/DEC)
 * ==================================================================== */

void pipe_out_start(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_ACK_STOP | PIPE_BIT_OUT_HOLD |
                                        PIPE_BIT_OUT_ACK_HOLD);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_RUN);
}

void pipe_out_stop_req(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_RUN | PIPE_BIT_OUT_HOLD);
}

bool pipe_out_hold(pipeline_t p, uint32_t timeout_ms) {
  if (!p || !p->stage_eg) {
    return false;
  }

  EventBits_t cur = xEventGroupGetBits(p->stage_eg);
  if ((cur & PIPE_BIT_OUT_RUN) == 0U) {
    return false;
  }

  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_ACK_HOLD);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_HOLD);

  /* Czekamy na ACK_HOLD, ale przerywamy natychmiast, jeśli CTRL zarządzi STOP
   */
  EventBits_t wait_mask =
      PIPE_BIT_OUT_ACK_HOLD | PIPE_BIT_OUT_ACK_STOP | PIPE_BIT_SHUTDOWN;
  EventBits_t bits = xEventGroupWaitBits(p->stage_eg, wait_mask, pdFALSE,
                                         pdFALSE, pdMS_TO_TICKS(timeout_ms));

  if ((bits & PIPE_BIT_OUT_ACK_HOLD) != 0U &&
      (bits & (PIPE_BIT_OUT_ACK_STOP | PIPE_BIT_SHUTDOWN)) == 0U) {
    return true;
  }

  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_HOLD | PIPE_BIT_OUT_ACK_HOLD);
  return false;
}

void pipe_out_release(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_OUT_HOLD | PIPE_BIT_OUT_ACK_HOLD);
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

  xEventGroupClearBits(p->stage_eg, PIPE_BIT_IN_RUN | PIPE_BIT_DEC_RUN |
                                        PIPE_BIT_OUT_RUN | PIPE_BIT_OUT_HOLD);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_SHUTDOWN);

  EventBits_t bits =
      xEventGroupWaitBits(p->stage_eg, PIPE_BITS_ALL_EXITED, pdFALSE, pdTRUE,
                          pdMS_TO_TICKS(timeout_ms));

  return ((bits & PIPE_BITS_ALL_EXITED) == PIPE_BITS_ALL_EXITED);
}

/* ====================================================================
 * 2. Główna pętla taska OUT (CPU 1, najwyższy priorytet)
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

    /* 3. Chwilowe wstrzymanie na czas rekonfiguracji I2S
     * (ADEC_ERR_FORMAT_CHANGED) */
    if ((bits & PIPE_BIT_OUT_HOLD) != 0U) {
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_ACK_HOLD);
      while ((xEventGroupGetBits(p->stage_eg) &
              (PIPE_BIT_OUT_HOLD | PIPE_BIT_OUT_RUN | PIPE_BIT_SHUTDOWN)) ==
             (PIPE_BIT_OUT_HOLD | PIPE_BIT_OUT_RUN)) {
        vTaskDelay(pdMS_TO_TICKS(1));
      }
      continue;
    }

    /* 4. Pobranie ciągłego bloku próbek PCM zero-copy z buf_pcm */
    void *rptr = NULL;
    size_t racq = 0;
    abuf_err_t aerr =
        abuf_read_acquire(p->buf_pcm, &rptr, PIPE_MAX_PCM_FRAME_BYTES, &racq);

    if (aerr == ABUF_OK && racq > 0U) {
      size_t written = 0;
      ai2s_err_t ierr = ai2s_write(p->i2s_tx, rptr, racq, &written);
      abuf_read_release(p->buf_pcm, (ierr == AI2S_OK) ? written : 0U);

      if (ierr != AI2S_OK) {
        EventBits_t now = xEventGroupGetBits(p->stage_eg);
        if ((now & PIPE_BIT_OUT_RUN) != 0U && (now & PIPE_BIT_OUT_HOLD) == 0U) {
          PIPE_LOGE("ai2s_write failed: %s", ai2s_err_to_str(ierr));
          vTaskDelay(pdMS_TO_TICKS(PIPE_WAIT_TIMEOUT_MS));
        }
      }
      continue;
    }

    /* 5. Bufor PCM pusty — sprawdzamy koniec strumienia (EOS) lub underrun */
    bool stream_eos = p->cur_src.is_raw_pcm ? atomic_load(&p->input_eos)
                                            : atomic_load(&p->decode_eos);
    if (stream_eos) {
      /* Ponowne sprawdzenie po odczycie flagi EOS gwarantuje pobranie
       * ostatniej ramki zatwierdzonej tuż przed ustawieniem decode_eos */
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
  }

  xEventGroupSetBits(p->stage_eg, PIPE_BIT_OUT_ACK_EXIT);
  vTaskDelete(NULL);
}
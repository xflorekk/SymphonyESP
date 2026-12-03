/**
 * @file pipeline_dec.c
 * @brief Etap DEC potoku audio (buf_cmp -> adec_decode -> buf_pcm).
 */

#include "pipeline_priv.h"
#include <string.h>

/* ====================================================================
 * 1. API sterujące etapem DEC (wywoływane przez CTRL)
 * ==================================================================== */

void pipe_dec_start(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_RUN);
}

void pipe_dec_stop_req(pipeline_t p) {
  if (!p || !p->stage_eg) {
    return;
  }
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_RUN);
  if (p->fmt_ack_sem) {
    xSemaphoreGive(p->fmt_ack_sem);
  }
}

/* ====================================================================
 * 2. Funkcje pomocnicze dekodera (zmiana formatu i zgłaszanie błędów)
 * ==================================================================== */

/**
 * @brief Zleca etapowi OUT rekonfigurację buf_pcm i I2S TX oraz czeka na
 *        potwierdzenie przed dalszym zapisem do buf_pcm.
 */
static bool request_format_change(pipeline_t p, const adec_info_t *hint_info,
                                  const uint8_t *first_pcm,
                                  size_t first_pcm_bytes) {
  adec_info_t new_info = {0};
  if (hint_info && hint_info->sample_rate > 0U) {
    new_info = *hint_info;
  } else if (adec_get_info(p->dec, &new_info) != ADEC_OK) {
    PIPE_LOGE("Failed to get stream info after format change");
    return false;
  }

  if (new_info.sample_rate == 0U ||
      (new_info.channels != 1U && new_info.channels != 2U) ||
      (new_info.bits != 16U && new_info.bits != 24U && new_info.bits != 32U)) {
    PIPE_LOGE("Invalid stream info after format change");
    return false;
  }

  if (first_pcm_bytes > PIPE_MAX_PCM_FRAME_BYTES) {
    PIPE_LOGE("Initial PCM frame too large (%u B)", (unsigned)first_pcm_bytes);
    return false;
  }

  if (first_pcm && first_pcm_bytes > 0U) {
    memcpy(p->fmt_pcm_buf, first_pcm, first_pcm_bytes);
  }

  /* Oczyszczamy ewentualny stary token przed zgłoszeniem nowego żądania */
  xSemaphoreTake(p->fmt_ack_sem, 0);

  p->pending_fmt_info = new_info;
  p->pending_fmt_bytes = first_pcm_bytes;
  p->pending_fmt_ok = false;

  /* Publikujemy żądanie dla pipe_out_task (release gwarantuje widoczność pól)
   */
  atomic_store_explicit(&p->fmt_change_pending, true, memory_order_release);

  /* Czekamy, aż pipe_out_task opróżni stary buf_pcm i zrekonfiguruje I2S */
  while (atomic_load_explicit(&p->fmt_change_pending, memory_order_acquire)) {
    EventBits_t bits = xEventGroupGetBits(p->stage_eg);
    if ((bits & PIPE_BIT_DEC_RUN) == 0U || (bits & PIPE_BIT_SHUTDOWN) != 0U) {
      atomic_store_explicit(&p->fmt_change_pending, false,
                            memory_order_release);
      return false;
    }
    xSemaphoreTake(p->fmt_ack_sem, pdMS_TO_TICKS(PIPE_WAIT_TIMEOUT_MS));
  }

  return p->pending_fmt_ok;
}

static void report_decode_error(pipeline_t p, pipeline_err_t err) {
  xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_RUN);
  xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
  if (p->on_stage_evt) {
    pipe_stage_evt_t evt = {
        .type = PIPE_STAGE_EVT_DEC_ERROR,
        .err = err,
    };
    p->on_stage_evt(p, &evt);
  }
}

/* ====================================================================
 * 3. Główna pętla taska DEC (CPU 1, stos 20 KB)
 * ==================================================================== */

void pipe_dec_task(void *arg) {
  pipeline_t p = (pipeline_t)arg;

  size_t seam_len = 0;
  size_t seam_off = 0;

  while (true) {
    EventBits_t bits = xEventGroupGetBits(p->stage_eg);

    /* 1. Trwałe zakończenie pracy przy pipeline_destroy() */
    if ((bits & PIPE_BIT_SHUTDOWN) != 0U) {
      break;
    }

    /* 2. Parkowanie, gdy etap nie jest uruchomiony */
    if ((bits & PIPE_BIT_DEC_RUN) == 0U) {
      seam_len = 0;
      seam_off = 0;
      xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
      xEventGroupWaitBits(p->stage_eg, PIPE_BIT_DEC_RUN | PIPE_BIT_SHUTDOWN,
                          pdFALSE, pdFALSE, portMAX_DELAY);
      continue;
    }

    /* 3. Rezerwacja ciągłego okna wyjściowego w buf_pcm (Bip-Buffer wrap) */
    void *pcm_wptr = NULL;
    size_t pcm_wacq = 0;
    abuf_err_t pcm_err = abuf_write_acquire(
        p->buf_pcm, &pcm_wptr, PIPE_MAX_PCM_FRAME_BYTES, &pcm_wacq);

    if (pcm_err == ABUF_OK && pcm_wacq < PIPE_MAX_PCM_FRAME_BYTES) {
      abuf_write_commit(p->buf_pcm, 0U);
      if (abuf_write_wrap(p->buf_pcm) == ABUF_OK) {
        pcm_err = abuf_write_acquire(p->buf_pcm, &pcm_wptr,
                                     PIPE_MAX_PCM_FRAME_BYTES, &pcm_wacq);
      } else {
        pcm_wacq = 0U;
      }
    }

    if (pcm_err != ABUF_OK || pcm_wacq < PIPE_MAX_PCM_FRAME_BYTES) {
      if (pcm_err == ABUF_OK && pcm_wacq > 0U) {
        abuf_write_commit(p->buf_pcm, 0U);
      }
      abuf_wait_space(p->buf_pcm, PIPE_WAIT_TIMEOUT_MS);
      continue;
    }

    /* 4. Przygotowanie danych wejściowych (zero-copy z buf_cmp lub seam_buf) */
    bool in_eos = atomic_load(&p->input_eos);
    const uint8_t *in_ptr = NULL;
    size_t in_len = 0;
    bool using_seam = (seam_len > seam_off);

    if (using_seam) {
      size_t rem = seam_len - seam_off;
      if (seam_off > 0U && rem > 0U) {
        memmove(p->seam_buf, p->seam_buf + seam_off, rem);
      }
      seam_len = rem;
      seam_off = 0;

      size_t space = PIPE_SEAM_BUF_BYTES - seam_len;
      if (space > 0U) {
        void *rptr = NULL;
        size_t racq = 0;
        if (abuf_read_acquire(p->buf_cmp, &rptr, space, &racq) == ABUF_OK &&
            racq > 0U) {
          memcpy(p->seam_buf + seam_len, rptr, racq);
          abuf_read_release(p->buf_cmp, racq);
          seam_len += racq;
        }
      }

      in_ptr = p->seam_buf;
      in_len = seam_len;
    } else {
      void *rptr = NULL;
      size_t racq = 0;
      abuf_read_acquire(p->buf_cmp, &rptr, PIPE_SEAM_BUF_BYTES, &racq);

      if (racq == 0U) {
        in_eos = atomic_load(&p->input_eos);
        abuf_read_acquire(p->buf_cmp, &rptr, PIPE_SEAM_BUF_BYTES, &racq);

        if (racq == 0U) {
          if (in_eos) {
            uint8_t eos_dummy = 0;
            size_t dummy_cons = 0;
            size_t tail_prod = 0;
            adec_info_t new_info = {0};
            adec_err_t ferr =
                adec_decode(p->dec, &eos_dummy, 0U, true, &dummy_cons, pcm_wptr,
                            pcm_wacq, &tail_prod, &new_info);
            if (ferr == ADEC_ERR_FORMAT_CHANGED) {
              abuf_write_commit(p->buf_pcm, 0U);
              if (!request_format_change(p, &new_info, (uint8_t *)pcm_wptr,
                                         tail_prod)) {
                if ((xEventGroupGetBits(p->stage_eg) & PIPE_BIT_DEC_RUN) !=
                    0U) {
                  report_decode_error(p, PIPE_ERR_FAIL);
                }
                continue;
              }
            } else if (ferr == ADEC_OK && tail_prod > 0U) {
              abuf_write_commit(p->buf_pcm, tail_prod);
            } else {
              abuf_write_commit(p->buf_pcm, 0U);
            }

            atomic_store(&p->decode_eos, true);
            xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_RUN);
            xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
          } else {
            abuf_write_commit(p->buf_pcm, 0U);
            abuf_wait_data(p->buf_cmp, PIPE_WAIT_TIMEOUT_MS);
          }
          continue;
        }
      }

      in_ptr = (const uint8_t *)rptr;
      in_len = racq;
    }

    /* 5. Dekodowanie paczki */
    size_t consumed = 0;
    size_t produced = 0;
    adec_info_t new_info = {0};
    adec_err_t derr = adec_decode(p->dec, in_ptr, in_len, in_eos, &consumed,
                                  pcm_wptr, pcm_wacq, &produced, &new_info);

    if (using_seam) {
      seam_off += consumed;
      if (seam_off >= seam_len) {
        seam_len = 0;
        seam_off = 0;
      }
    } else if (consumed > 0U) {
      abuf_read_release(p->buf_cmp, consumed);
    }

    /* 6. Obsługa wyniku dekodowania (każda gałąź zamyka write_acquire) */
    if (derr == ADEC_ERR_FORMAT_CHANGED) {
      abuf_write_commit(p->buf_pcm, 0U);
      if (!request_format_change(p, &new_info, (uint8_t *)pcm_wptr, produced)) {
        if ((xEventGroupGetBits(p->stage_eg) & PIPE_BIT_DEC_RUN) != 0U) {
          report_decode_error(p, PIPE_ERR_FAIL);
        }
      }
      continue;
    }

    if (derr == ADEC_OK) {
      abuf_write_commit(p->buf_pcm, produced);

      if (consumed == 0U && produced == 0U) {
        if (!using_seam && in_len > 0U && in_len <= PIPE_SEAM_BUF_BYTES) {
          memcpy(p->seam_buf, in_ptr, in_len);
          abuf_read_release(p->buf_cmp, in_len);
          seam_len = in_len;
          seam_off = 0;
          continue;
        }

        if (using_seam && seam_len >= PIPE_SEAM_BUF_BYTES) {
          PIPE_LOGE("Compressed frame exceeds seam buffer (%u B)",
                    (unsigned)PIPE_SEAM_BUF_BYTES);
          report_decode_error(p, PIPE_ERR_FAIL);
          continue;
        }

        if (in_eos) {
          atomic_store(&p->decode_eos, true);
          xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_RUN);
          xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
          continue;
        }

        abuf_wait_data(p->buf_cmp, PIPE_WAIT_TIMEOUT_MS);
      }
      continue;
    }

    /* ADEC_ERR_NO_SPACE lub błąd dekodera — zamykamy otwartą rezerwację 0 B */
    abuf_write_commit(p->buf_pcm, 0U);

    if (derr == ADEC_ERR_NO_SPACE) {
      abuf_wait_space(p->buf_pcm, PIPE_WAIT_TIMEOUT_MS);
      continue;
    }

    if (consumed == 0U) {
      PIPE_LOGE("Decoder fatal error: %s", adec_err_to_str(derr));
      report_decode_error(p, PIPE_ERR_FAIL);
    }
  }

  xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_EXIT);
  vTaskDelete(NULL);
}
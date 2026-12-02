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
}

/* ====================================================================
 * 2. Funkcje pomocnicze dekodera (zmiana formatu i domykanie strumienia)
 * ==================================================================== */

/**
 * @brief Obsługuje zdarzenie ADEC_ERR_FORMAT_CHANGED wraz z zachowaniem
 *        pierwszej ramki nowego strumienia już zdekodowanej w first_pcm.
 */
static bool apply_format_change(pipeline_t p, const uint8_t *first_pcm,
                                size_t first_pcm_bytes) {
  adec_info_t new_info = {0};
  if (adec_get_info(p->dec, &new_info) != ADEC_OK ||
      new_info.sample_rate == 0U ||
      (new_info.channels != 1U && new_info.channels != 2U) ||
      (new_info.bits != 16U && new_info.bits != 24U && new_info.bits != 32U)) {
    PIPE_LOGE("Invalid stream info after format change");
    return false;
  }

  uint8_t container_bytes = (new_info.bits == 16U) ? 2U : 4U;
  ai2s_audio_cfg_t new_i2s_cfg = {
      .rate = new_info.sample_rate,
      .bits = new_info.bits,
      .mode = new_info.channels,
      .frame_size = (uint8_t)(container_bytes * new_info.channels),
  };

  /* 1. Jeśli w buf_pcm są jeszcze stare próbki z poprzedniego utworu,
   *    czekamy aż etap OUT je opróżni (zabezpieczamy pierwszą ramkę w seam_buf)
   */
  uint8_t *saved_frame = NULL;
  if (first_pcm_bytes > 0U && first_pcm_bytes <= PIPE_SEAM_BUF_BYTES) {
    memcpy(p->seam_buf, first_pcm, first_pcm_bytes);
    saved_frame = p->seam_buf;
  }

  /* 2. Wstrzymujemy etap OUT na czas rekonfiguracji bufora i sprzętu I2S */
  if (!pipe_out_hold(p, 500U)) {
    return false;
  }

  bool ok = false;
  do {
    if (abuf_reinit(p->buf_pcm, new_i2s_cfg.frame_size, p->pcm_buf_bytes) !=
        ABUF_OK) {
      PIPE_LOGE("buf_pcm reinit failed (%u Hz, %u ch, %u bit)",
                (unsigned)new_info.sample_rate, new_info.channels,
                new_info.bits);
      break;
    }

    if (ai2s_disable(p->i2s_tx) != AI2S_OK ||
        ai2s_reconfig(p->i2s_tx, &new_i2s_cfg) != AI2S_OK ||
        ai2s_enable(p->i2s_tx) != AI2S_OK) {
      PIPE_LOGE("ai2s reconfig failed (%u Hz, %u ch, %u bit)",
                (unsigned)new_info.sample_rate, new_info.channels,
                new_info.bits);
      break;
    }

    /* 3. Zapisujemy pierwszą ramkę nowego formatu od indeksu 0 buf_pcm */
    if (saved_frame && first_pcm_bytes > 0U) {
      void *new_wptr = NULL;
      size_t new_wacq = 0;
      if (abuf_write_acquire(p->buf_pcm, &new_wptr, first_pcm_bytes,
                             &new_wacq) != ABUF_OK ||
          new_wacq < first_pcm_bytes) {
        PIPE_LOGE("Failed to commit initial frame after buf_pcm reinit");
        break;
      }
      memcpy(new_wptr, saved_frame, first_pcm_bytes);
      abuf_write_commit(p->buf_pcm, first_pcm_bytes);
    }

    ok = true;
  } while (false);

  pipe_out_release(p);

  if (ok && p->on_stage_evt) {
    pipe_stage_evt_t evt = {
        .type = PIPE_STAGE_EVT_FORMAT_CHANGED,
        .info = new_info,
    };
    p->on_stage_evt(p, &evt);
  }

  return ok;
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
 * 3. Główna pętla taska DEC (CPU 1, stos 16 KB)
 * ==================================================================== */

void pipe_dec_task(void *arg) {
  pipeline_t p = (pipeline_t)arg;

  /* Stan sklejania pojedynczej ramki rozciętej na granicy pierścienia buf_cmp
   */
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
    abuf_write_wrap(p->buf_pcm, PIPE_MAX_PCM_FRAME_BYTES);
    void *pcm_wptr = NULL;
    size_t pcm_wacq = 0;
    abuf_err_t pcm_err = abuf_write_acquire(
        p->buf_pcm, &pcm_wptr, PIPE_MAX_PCM_FRAME_BYTES, &pcm_wacq);

    if (pcm_err != ABUF_OK || pcm_wacq < PIPE_MAX_PCM_FRAME_BYTES) {
      abuf_wait_space(p->buf_pcm, PIPE_WAIT_TIMEOUT_MS);
      continue;
    }

    /* 4. Przygotowanie danych wejściowych (zero-copy z buf_cmp lub seam_buf) */
    bool in_eos = atomic_load(&p->input_eos);
    const uint8_t *in_ptr = NULL;
    size_t in_len = 0;
    bool using_seam = (seam_len > seam_off);

    if (using_seam) {
      /* Przesuwamy nieskonsumowaną resztę na początek seam_buf i dopełniamy */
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
        /* Ponowny odczyt po sprawdzeniu input_eos chroni przed utratą
         * ostatniej paczki zapisanej tuż przed ustawieniem flagi EOS */
        in_eos = atomic_load(&p->input_eos);
        abuf_read_acquire(p->buf_cmp, &rptr, PIPE_SEAM_BUF_BYTES, &racq);

        if (racq == 0U) {
          if (in_eos) {
            /* Domknięcie resztek z dekodera przy pustym wejściu */
            size_t dummy_cons = 0;
            size_t tail_prod = 0;
            adec_err_t ferr =
                adec_decode(p->dec, NULL, 0U, &dummy_cons, (uint8_t *)pcm_wptr,
                            pcm_wacq, &tail_prod, true);
            if (ferr == ADEC_ERR_FORMAT_CHANGED) {
              if (!apply_format_change(p, (uint8_t *)pcm_wptr, tail_prod)) {
                report_decode_error(p, PIPE_ERR_FAIL);
                continue;
              }
            } else if (ferr == ADEC_OK && tail_prod > 0U) {
              abuf_write_commit(p->buf_pcm, tail_prod);
            }

            atomic_store(&p->decode_eos, true);
            xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_RUN);
            xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
          } else {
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
    adec_err_t derr =
        adec_decode(p->dec, in_ptr, in_len, &consumed, (uint8_t *)pcm_wptr,
                    pcm_wacq, &produced, in_eos);

    /* Aktualizacja wskaźnika odczytu wejścia */
    if (using_seam) {
      seam_off += consumed;
      if (seam_off >= seam_len) {
        seam_len = 0;
        seam_off = 0;
      }
    } else if (consumed > 0U) {
      abuf_read_release(p->buf_cmp, consumed);
    }

    /* 6. Obsługa wyniku dekodowania */
    if (derr == ADEC_ERR_FORMAT_CHANGED) {
      if (!apply_format_change(p, (uint8_t *)pcm_wptr, produced)) {
        report_decode_error(p, PIPE_ERR_FAIL);
        continue;
      }
      continue;
    }

    if (derr == ADEC_OK) {
      if (produced > 0U) {
        abuf_write_commit(p->buf_pcm, produced);
      }

      /* Brak postępu (consumed == 0 && produced == 0): ramka jest niepełna
       * lub przecięta granicą pierścienia buf_cmp */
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
          /* Niepełne śmieci na samym końcu pliku -> kończymy strumień */
          atomic_store(&p->decode_eos, true);
          xEventGroupClearBits(p->stage_eg, PIPE_BIT_DEC_RUN);
          xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_STOP);
          continue;
        }

        abuf_wait_data(p->buf_cmp, PIPE_WAIT_TIMEOUT_MS);
      }
      continue;
    }

    if (derr == ADEC_ERR_NO_SPACE) {
      abuf_wait_space(p->buf_pcm, PIPE_WAIT_TIMEOUT_MS);
      continue;
    }

    /* Błąd dekodera: jeśli przesunął strumień (consumed > 0), próbujemy dalej
     * (resynchronizacja MP3/AAC); jeśli stanął w miejscu — błąd krytyczny */
    if (consumed == 0U) {
      PIPE_LOGE("Decoder fatal error: %s", adec_err_to_str(derr));
      report_decode_error(p, PIPE_ERR_FAIL);
    }
  }

  xEventGroupSetBits(p->stage_eg, PIPE_BIT_DEC_ACK_EXIT);
  vTaskDelete(NULL);
}
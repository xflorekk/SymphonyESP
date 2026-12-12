/**
 * @file adec.c
 * @brief Implementacja dekodera audio (oparty o esp_audio_simple_dec).
 */

#include "adec.h"
#include <stdlib.h>
#include <string.h>

struct adec_s {
  esp_audio_simple_dec_handle_t handle;
  adec_codec_t codec;
  adec_info_t info;
  adec_diag_t diag;
};

static int adec_to_esp_type(adec_codec_t codec) {
  switch (codec) {
  case ADEC_CODEC_MP3:
    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
  case ADEC_CODEC_AAC:
    return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
  case ADEC_CODEC_FLAC:
    return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
  case ADEC_CODEC_WAV:
    return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
  case ADEC_CODEC_OPUS:
    return ESP_AUDIO_SIMPLE_DEC_TYPE_RAW_OPUS;
  default:
    return -1;
  }
}

void adec_init(void) {
  esp_audio_dec_register_default();
  esp_audio_simple_dec_register_default();
}

adec_err_t adec_create(const adec_cfg_t *cfg, adec_t *out) {
  if (!cfg || !out) {
    return ADEC_ERR_INVALID_ARG;
  }
  *out = NULL;

  static bool s_decoders_registered = false;
  if (!s_decoders_registered) {
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();
    s_decoders_registered = true;
  }

  int esp_type = adec_to_esp_type(cfg->codec);
  if (esp_type == -1) {
    return ADEC_ERR_NOT_SUPPORTED;
  }

  adec_t dec = calloc(1, sizeof(*dec));
  if (!dec) {
    return ADEC_ERR_NO_MEM;
  }

  esp_audio_simple_dec_cfg_t ecfg = {.dec_type = esp_type};
  if (esp_audio_simple_dec_open(&ecfg, &dec->handle) != ESP_AUDIO_ERR_OK) {
    free(dec);
    return ADEC_ERR_NO_MEM;
  }

  dec->codec = cfg->codec;
  *out = dec;
  return ADEC_OK;
}

adec_err_t adec_reinit(adec_t dec, const adec_cfg_t *cfg) {
  if (!dec || !cfg) {
    return ADEC_ERR_INVALID_ARG;
  }
  int esp_type = adec_to_esp_type(cfg->codec);
  if (esp_type == -1) {
    return ADEC_ERR_NOT_SUPPORTED;
  }

  if (dec->handle) {
    esp_audio_simple_dec_close(dec->handle);
    dec->handle = NULL;
  }

  memset(&dec->info, 0, sizeof(dec->info));
  memset(&dec->diag, 0, sizeof(dec->diag));

  esp_audio_simple_dec_cfg_t ecfg = {.dec_type = esp_type};
  if (esp_audio_simple_dec_open(&ecfg, &dec->handle) != ESP_AUDIO_ERR_OK) {
    return ADEC_ERR_NO_MEM;
  }

  dec->codec = cfg->codec;
  return ADEC_OK;
}

adec_err_t adec_destroy(adec_t dec) {
  if (!dec) {
    return ADEC_ERR_INVALID_ARG;
  }
  if (dec->handle) {
    esp_audio_simple_dec_close(dec->handle);
  }
  free(dec);
  return ADEC_OK;
}

adec_err_t adec_decode(adec_t dec, const void *in, size_t in_len, bool eos,
                       size_t *consumed, void *out, size_t out_cap,
                       size_t *produced, adec_info_t *new_info) {
  if (!dec || !dec->handle || !in || !out || !consumed || !produced) {
    return ADEC_ERR_INVALID_ARG;
  }

  *consumed = 0;
  *produced = 0;

  if (out_cap == 0 || (in_len == 0 && !eos)) {
    return ADEC_OK;
  }

  // Gdy format jest jeszcze nieznany (bits == 0) lub 24-bitowy, ograniczamy
  // okno wyjściowe o 1/4, aby rozszerzenie próbek 3 B -> 4 B (left-justified)
  // nigdy nie przekroczyło out_cap — również przy pierwszej ramce strumienia.
  size_t safe_out_cap = out_cap;
  if (dec->info.bits == 0 || dec->info.bits == 24) {
    safe_out_cap = (out_cap / 4) * 3;
  }

  if (safe_out_cap == 0) {
    return ADEC_ERR_NO_SPACE;
  }

  esp_audio_simple_dec_raw_t raw = {
      .buffer = (uint8_t *)in,
      .len = (uint32_t)in_len,
      .eos = eos,
      .consumed = 0,
  };

  esp_audio_simple_dec_out_t frame = {
      .buffer = out,
      .len = (uint32_t)safe_out_cap,
      .decoded_size = 0,
  };

  esp_audio_err_t err = esp_audio_simple_dec_process(dec->handle, &raw, &frame);

  if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
    *consumed = raw.consumed;
    dec->diag.bytes_in += *consumed;
    return ADEC_ERR_NO_SPACE;
  }

  if (err == ESP_AUDIO_ERR_DATA_LACK) {
    *consumed = raw.consumed;
    dec->diag.bytes_in += *consumed;
    return ADEC_OK;
  }

  if (err != ESP_AUDIO_ERR_OK) {
    dec->diag.errors++;
    ADEC_LOGE("decode error: %d", err);
    return ADEC_ERR_DECODE;
  }

  *consumed = raw.consumed;
  *produced = frame.decoded_size;
  dec->diag.bytes_in += *consumed;

  esp_audio_simple_dec_info_t esp_info = {0};
  bool format_changed = false;

  if (esp_audio_simple_dec_get_info(dec->handle, &esp_info) ==
      ESP_AUDIO_ERR_OK) {
    if (esp_info.sample_rate != dec->info.sample_rate ||
        esp_info.channel != dec->info.channels ||
        esp_info.bits_per_sample != dec->info.bits) {

      dec->info.sample_rate = esp_info.sample_rate;
      dec->info.channels = esp_info.channel;
      dec->info.bits = esp_info.bits_per_sample;
      dec->info.bitrate = esp_info.bitrate;
      format_changed = true;

      if (new_info) {
        *new_info = dec->info;
      }
    }
  }

  // Konwersja 24-bit (3 B) -> 32-bit left-justified (4 B) w miejscu (in-place)
  if (dec->info.bits == 24 && *produced > 0) {
    size_t num_samples = *produced / 3;
    size_t new_size = num_samples * 4;

    if (new_size > out_cap) {
      ADEC_LOGE("BUG: 24-bit expansion overflow (%u > %u)", (unsigned)new_size,
                (unsigned)out_cap);
      return ADEC_ERR_NO_SPACE;
    }

    uint8_t *ptr = (uint8_t *)out;
    for (int32_t i = (int32_t)num_samples - 1; i >= 0; i--) {
      uint32_t val = ((uint32_t)ptr[i * 3 + 2] << 24) |
                     ((uint32_t)ptr[i * 3 + 1] << 16) |
                     ((uint32_t)ptr[i * 3 + 0] << 8);
      memcpy(&ptr[i * 4], &val, 4);
    }
    *produced = new_size;
  }

  dec->diag.bytes_out += *produced;
  if (*produced > 0) {
    dec->diag.frames_decoded++;
  }

  if (format_changed) {
    ADEC_LOGI("Format changed: %lu Hz, %u ch, %u bits",
              (unsigned long)dec->info.sample_rate, dec->info.channels,
              dec->info.bits);
    return ADEC_ERR_FORMAT_CHANGED;
  }

  return ADEC_OK;
}

adec_err_t adec_reset(adec_t dec) {
  if (!dec) {
    return ADEC_ERR_INVALID_ARG;
  }

  int esp_type = adec_to_esp_type(dec->codec);
  if (esp_type == -1) {
    return ADEC_ERR_NOT_SUPPORTED;
  }

  // esp_audio_simple_dec_reset() nie resetuje stanu es_parser dla nowego pliku,
  // dlatego zamykwamy i otwieramy kontekst na nowo (bez zerowania dec->diag).
  if (dec->handle) {
    esp_audio_simple_dec_close(dec->handle);
    dec->handle = NULL;
  }

  memset(&dec->info, 0, sizeof(dec->info));

  esp_audio_simple_dec_cfg_t ecfg = {.dec_type = esp_type};
  if (esp_audio_simple_dec_open(&ecfg, &dec->handle) != ESP_AUDIO_ERR_OK) {
    return ADEC_ERR_NO_MEM;
  }

  return ADEC_OK;
}

adec_err_t adec_get_info(adec_t dec, adec_info_t *out) {
  if (!dec || !out) {
    return ADEC_ERR_INVALID_ARG;
  }
  *out = dec->info;
  return ADEC_OK;
}

adec_err_t adec_get_diag(adec_t dec, adec_diag_t *out) {
  if (!dec || !out) {
    return ADEC_ERR_INVALID_ARG;
  }
  *out = dec->diag;
  return ADEC_OK;
}

adec_err_t adec_reset_diag(adec_t dec) {
  if (!dec) {
    return ADEC_ERR_INVALID_ARG;
  }
  memset(&dec->diag, 0, sizeof(dec->diag));
  return ADEC_OK;
}

const char *adec_err_to_str(adec_err_t err) {
  switch (err) {
  case ADEC_OK:
    return "OK";
  case ADEC_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case ADEC_ERR_NO_MEM:
    return "NO_MEM";
  case ADEC_ERR_NOT_SUPPORTED:
    return "NOT_SUPPORTED";
  case ADEC_ERR_DECODE:
    return "DECODE";
  case ADEC_ERR_FORMAT_CHANGED:
    return "FORMAT_CHANGED";
  case ADEC_ERR_NO_SPACE:
    return "NO_SPACE";
  default:
    return "UNKNOWN";
  }
}
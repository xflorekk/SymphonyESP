/**
 * @file ai2s.c
 * @brief Implementacja sterownika I2S dla audio.
 */

#include "ai2s.h"
#include <stdlib.h>
#include <string.h>

struct ai2s_s {
  i2s_chan_handle_t handle;
  ai2s_cfg_t cfg;
  bool is_enabled;
  ai2s_diag_t diag;
};

/* ====================================================================
 * Helpery wewnętrzne (mapowanie i konfiguracja)
 * ==================================================================== */

static i2s_data_bit_width_t map_bits(uint8_t bits) {
  switch (bits) {
  case 16:
    return I2S_DATA_BIT_WIDTH_16BIT;
  case 24:
    // Dla 24-bit używamy kontenera 32-bit (Left Justified),
    // ponieważ adec konwertuje próbki 3-bajtowe na 4-bajtowe.
    return I2S_DATA_BIT_WIDTH_32BIT;
  case 32:
    return I2S_DATA_BIT_WIDTH_32BIT;
  default:
    return I2S_DATA_BIT_WIDTH_16BIT;
  }
}

static i2s_slot_mode_t map_mode(uint8_t mode) {
  if (mode == 1)
    return I2S_SLOT_MODE_MONO;
  return I2S_SLOT_MODE_STEREO;
}

static i2s_std_clk_config_t make_clk_config(uint32_t rate) {
  i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
  clk.clk_src = AI2S_CLK_SRC;
  clk.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  return clk;
}

static i2s_std_slot_config_t make_slot_config(uint8_t bits, uint8_t mode) {
  i2s_data_bit_width_t bit_width = map_bits(bits);
  i2s_slot_mode_t slot_mode = map_mode(mode);

  i2s_std_slot_config_t slot_cfg =
      I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bit_width, slot_mode);

  return slot_cfg;
}

static bool validate_audio_cfg(const ai2s_audio_cfg_t *cfg) {
  if (!cfg || cfg->rate == 0)
    return false;
  if (cfg->bits != 16 && cfg->bits != 24 && cfg->bits != 32)
    return false;
  if (cfg->mode != 1 && cfg->mode != 2)
    return false;

  uint8_t container_bytes = (cfg->bits == 16) ? 2 : 4;
  if (cfg->frame_size != (uint8_t)(container_bytes * cfg->mode))
    return false;

  return true;
}

/* ====================================================================
 * API
 * ==================================================================== */

ai2s_err_t ai2s_create(const ai2s_cfg_t *cfg, ai2s_t *out) {
  if (out) {
    *out = NULL;
  }
  if (!cfg || !out || !validate_audio_cfg(&cfg->audio_cfg)) {
    return AI2S_ERR_INVALID_ARG;
  }
  if (cfg->dma_cfg.dma_buf_count < 2 || cfg->dma_cfg.dma_buf_len == 0) {
    return AI2S_ERR_INVALID_ARG;
  }

  ai2s_t h = calloc(1, sizeof(*h));
  if (!h)
    return AI2S_ERR_NO_MEM;

  h->cfg = *cfg;

  i2s_chan_config_t chan_cfg = {
      .id = cfg->port,
      .role = cfg->role,
      .dma_desc_num = cfg->dma_cfg.dma_buf_count,
      .dma_frame_num = cfg->dma_cfg.dma_buf_len,
      .auto_clear = cfg->dma_cfg.auto_clear,
  };

  esp_err_t err = i2s_new_channel(&chan_cfg, cfg->is_tx ? &h->handle : NULL,
                                  cfg->is_tx ? NULL : &h->handle);
  if (err != ESP_OK) {
    free(h);
    return AI2S_ERR_NO_MEM;
  }

  i2s_std_config_t std_cfg = {
      .clk_cfg = make_clk_config(cfg->audio_cfg.rate),
      .slot_cfg = make_slot_config(cfg->audio_cfg.bits, cfg->audio_cfg.mode),
      .gpio_cfg =
          {
              .mclk = cfg->gpio_cfg.mclk_gpio,
              .bclk = cfg->gpio_cfg.bclk_gpio,
              .ws = cfg->gpio_cfg.ws_gpio,
              .dout = cfg->is_tx ? cfg->gpio_cfg.dout_gpio : I2S_GPIO_UNUSED,
              .din = cfg->is_tx ? I2S_GPIO_UNUSED : cfg->gpio_cfg.din_gpio,
          },
  };

  err = i2s_channel_init_std_mode(h->handle, &std_cfg);
  if (err != ESP_OK) {
    i2s_del_channel(h->handle);
    free(h);
    return AI2S_ERR_FAIL;
  }

  *out = h;
  return AI2S_OK;
}

ai2s_err_t ai2s_deinit(ai2s_t i2s) {
  if (!i2s)
    return AI2S_ERR_INVALID_ARG;
  if (i2s->handle) {
    if (i2s->is_enabled) {
      i2s_channel_disable(i2s->handle);
      i2s->is_enabled = false;
      i2s->diag.is_enabled = false;
    }
    i2s_del_channel(i2s->handle);
    i2s->handle = NULL;
  }
  return AI2S_OK;
}

ai2s_err_t ai2s_destroy(ai2s_t i2s) {
  if (!i2s)
    return AI2S_ERR_INVALID_ARG;
  ai2s_deinit(i2s);
  free(i2s);
  return AI2S_OK;
}

ai2s_err_t ai2s_enable(ai2s_t i2s) {
  if (!i2s || !i2s->handle)
    return AI2S_ERR_INVALID_ARG;
  if (i2s->is_enabled)
    return AI2S_OK;

  if (i2s_channel_enable(i2s->handle) != ESP_OK) {
    return AI2S_ERR_FAIL;
  }
  i2s->is_enabled = true;
  i2s->diag.is_enabled = true;
  return AI2S_OK;
}

ai2s_err_t ai2s_disable(ai2s_t i2s) {
  if (!i2s || !i2s->handle)
    return AI2S_ERR_INVALID_ARG;
  if (!i2s->is_enabled)
    return AI2S_OK;

  if (i2s_channel_disable(i2s->handle) != ESP_OK) {
    return AI2S_ERR_FAIL;
  }
  i2s->is_enabled = false;
  i2s->diag.is_enabled = false;
  return AI2S_OK;
}

ai2s_err_t ai2s_reconfig(ai2s_t i2s, const ai2s_audio_cfg_t *cfg) {
  if (!i2s || !i2s->handle || !validate_audio_cfg(cfg)) {
    return AI2S_ERR_INVALID_ARG;
  }

  // Rekonfiguracja tylko gdy kanał jest wyłączony
  if (i2s->is_enabled) {
    return AI2S_ERR_FAIL;
  }

  if (i2s->cfg.audio_cfg.rate == cfg->rate &&
      i2s->cfg.audio_cfg.bits == cfg->bits &&
      i2s->cfg.audio_cfg.mode == cfg->mode) {
    return AI2S_OK;
  }

  i2s_std_clk_config_t clk_cfg = make_clk_config(cfg->rate);
  esp_err_t err = i2s_channel_reconfig_std_clock(i2s->handle, &clk_cfg);
  if (err != ESP_OK)
    return AI2S_ERR_FAIL;

  i2s_std_slot_config_t slot_cfg = make_slot_config(cfg->bits, cfg->mode);
  err = i2s_channel_reconfig_std_slot(i2s->handle, &slot_cfg);
  if (err != ESP_OK)
    return AI2S_ERR_FAIL;

  i2s->cfg.audio_cfg = *cfg;
  i2s->diag.reconfig_cnt++;

  return AI2S_OK;
}

ai2s_err_t ai2s_write(ai2s_t i2s, const void *data, size_t len,
                      size_t *written) {
  if (!i2s || !i2s->handle || !i2s->cfg.is_tx || !data || !written) {
    return AI2S_ERR_INVALID_ARG;
  }

  if (len % i2s->cfg.audio_cfg.frame_size != 0) {
    return AI2S_ERR_INVALID_ARG;
  }

  *written = 0;

  if (!i2s->is_enabled) {
    i2s->diag.wr_err_cnt++;
    return AI2S_ERR_FAIL;
  }

  if (len == 0) {
    return AI2S_OK;
  }

  esp_err_t err =
      i2s_channel_write(i2s->handle, data, len, written, pdMS_TO_TICKS(1000));

  if (err == ESP_OK) {
    i2s->diag.wr_bytes += *written;
    i2s->diag.wr_frames += (*written / i2s->cfg.audio_cfg.frame_size);
    return AI2S_OK;
  }

  i2s->diag.wr_err_cnt++;
  return AI2S_ERR_FAIL;
}

ai2s_err_t ai2s_read(ai2s_t i2s, void *out, size_t len, size_t *read) {
  if (!i2s || !i2s->handle || i2s->cfg.is_tx || !out || !read) {
    return AI2S_ERR_INVALID_ARG;
  }

  if (len % i2s->cfg.audio_cfg.frame_size != 0) {
    return AI2S_ERR_INVALID_ARG;
  }

  *read = 0;

  if (!i2s->is_enabled) {
    i2s->diag.rd_err_cnt++;
    return AI2S_ERR_FAIL;
  }

  if (len == 0) {
    return AI2S_OK;
  }

  esp_err_t err = i2s_channel_read(i2s->handle, out, len, read, portMAX_DELAY);

  if (err == ESP_OK) {
    i2s->diag.rd_bytes += *read;
    i2s->diag.rd_frames += (*read / i2s->cfg.audio_cfg.frame_size);
    return AI2S_OK;
  }

  i2s->diag.rd_err_cnt++;
  return AI2S_ERR_FAIL;
}

ai2s_err_t ai2s_get_diag(ai2s_t i2s, ai2s_diag_t *out) {
  if (!i2s || !out)
    return AI2S_ERR_INVALID_ARG;
  *out = i2s->diag;
  out->is_enabled = i2s->is_enabled;
  return AI2S_OK;
}

ai2s_err_t ai2s_reset_diag(ai2s_t i2s) {
  if (!i2s)
    return AI2S_ERR_INVALID_ARG;
  memset(&i2s->diag, 0, sizeof(i2s->diag));
  i2s->diag.is_enabled = i2s->is_enabled;
  return AI2S_OK;
}

const char *ai2s_err_to_str(ai2s_err_t err) {
  switch (err) {
  case AI2S_OK:
    return "OK";
  case AI2S_ERR_INVALID_ARG:
    return "INVALID_ARG";
  case AI2S_ERR_NO_MEM:
    return "NO_MEM";
  case AI2S_ERR_FAIL:
    return "FAIL";
  default:
    return "UNKNOWN";
  }
}
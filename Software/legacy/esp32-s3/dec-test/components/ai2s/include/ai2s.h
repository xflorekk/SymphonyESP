/**
 * @file ai2s.h
 * @brief Sterownik I2S dla audio (TX/RX).
 */

#ifndef AI2S_H
#define AI2S_H

#include "ai2s_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ai2s_s *ai2s_t;

typedef enum {
  AI2S_OK = 0,
  AI2S_ERR_INVALID_ARG = -1,
  AI2S_ERR_NO_MEM = -2,
  AI2S_ERR_FAIL = -3,
} ai2s_err_t;

typedef struct {
  uint32_t dma_buf_count;
  uint32_t dma_buf_len;
  bool auto_clear;
} ai2s_dma_cfg_t;

typedef struct {
  int mclk_gpio; /*!< MCLK GPIO or GPIO_NUM_NC */
  int bclk_gpio; /*!< BCLK GPIO */
  int ws_gpio;   /*!< WS / LRCK GPIO */
  int dout_gpio; /*!< DOUT GPIO for TX, GPIO_NUM_NC for RX */
  int din_gpio;  /*!< DIN GPIO for RX, GPIO_NUM_NC for TX */
} ai2s_gpio_cfg_t;

typedef struct {
  uint32_t rate; /*!< Sample rate in Hz, e.g. 44100 */
  // i2s_data_bit_width_t bits; /*!< I2S_DATA_BIT_WIDTH_16BIT etc. */
  // i2s_slot_mode_t slot_mode; /*!< I2S_SLOT_MODE_STEREO / MONO */
  uint8_t bits;       /*!< Liczba bitów próbki 16 / 24 / 32*/
  uint8_t mode;       /*!< Tryb STEREO 2 / MONO 1*/
  uint8_t frame_size; /*!< Rozmiar ramki w bajtach (np. 4 dla 16-bit stereo, 8
                         dla 32-bit stereo) */
} ai2s_audio_cfg_t;

typedef struct {
  int port;        /*!< I2S port, e.g. I2S_NUM_0*/
  i2s_role_t role; /*!< I2S_ROLE_MASTER / I2S_ROLE_SLAVE*/
  bool is_tx;      /*!< true = TX, false = RX*/
  ai2s_audio_cfg_t audio_cfg;
  ai2s_gpio_cfg_t gpio_cfg;
  ai2s_dma_cfg_t dma_cfg;
} ai2s_cfg_t;

typedef struct {
  uint32_t wr_frames;    /*!< Liczba zapisanych ramek */
  uint32_t wr_bytes;     /*!< Łączna liczba zapisanych bajtów */
  uint32_t wr_err_cnt;   /*!< Liczba błędów zapisu */
  uint32_t rd_frames;    /*!< Liczba odczytanych ramek */
  uint32_t rd_bytes;     /*!< Łączna liczba odczytanych bajtów */
  uint32_t rd_err_cnt;   /*!< Liczba błędów odczytu */
  uint32_t reconfig_cnt; /*!< Liczba rekonfiguracji */
  bool is_enabled;       /*!< Czy kanał jest włączony */
} ai2s_diag_t;

/**
 * @brief Tworzy instancję drivera I2S.
 *
 * @param[in] cfg Konfiguracja. Nie może być NULL.
 * @param[out] out Wskaźnik na uchwyt. Po sukcesie *out != NULL.
 *
 * @return
 *      - AI2S_OK — sukces
 *      - AI2S_ERR_INVALID_ARG — złe argumenty
 *      - AI2S_ERR_NO_MEM — błąd alokacji lub inicjalizacji IDF
 */
ai2s_err_t ai2s_create(const ai2s_cfg_t *cfg, ai2s_t *out);

/**
 * @brief Deinicjalizuje sprzęt I2S, ale NIE zwalnia struktury.
 *
 * @note Użyteczne, gdy chcemy całkowicie zmienić tryb (np. TX na RX)
 *       bez niszczenia uchwytu. Aby ponownie użyć, trzeba wywołać ai2s_create
 * na nowo lub użyć ai2s_reconfig (jeśli to ta sama konfiguracja bazowa).
 */
ai2s_err_t ai2s_deinit(ai2s_t i2s);

/**
 * @brief Niszczy instancję drivera i zwalnia pamięć.
 */
ai2s_err_t ai2s_destroy(ai2s_t i2s);

/**
 * @brief Włącza kanał I2S (start zegara i DMA).
 */
ai2s_err_t ai2s_enable(ai2s_t i2s);

/**
 * @brief Wyłącza kanał I2S (stop zegara i DMA).
 */
ai2s_err_t ai2s_disable(ai2s_t i2s);

/**
 * @brief Rekonfiguruje parametry audio (rate, bits, slot_mode, frame_size).
 *
 * @param[in] i2s Uchwyt.
 * @param[in] cfg Nowe parametry audio. Nie może być NULL.
 *
 * @return
 *      - AI2S_OK — sukces
 *      - AI2S_ERR_INVALID_ARG — złe argumenty
 *      - AI2S_ERR_FAIL — błąd IDF
 *
 * @pre
 *      - Kanał MUSI być wyłączony (ai2s_disable) przed wywołaniem tej funkcji.
 * @post
 *      - Jeśli parametry są takie same jak obecne, funkcja nic nie robi.
 */
ai2s_err_t ai2s_reconfig(ai2s_t i2s, const ai2s_audio_cfg_t *cfg);

/**
 * @brief Zapisuje dane PCM do I2S (tylko tryb TX).
 *
 * @param[in] i2s Uchwyt.
 * @param[in] data Wskaźnik na dane (z abuf_pcm).
 * @param[in] len Rozmiar danych w bajtach. MUSI być wielokrotnością frame_size.
 * @param[out] written Ile bajtów faktycznie zapisano.
 *
 * @return
 *      - AI2S_OK — sukces
 *      - AI2S_ERR_INVALID_ARG — złe argumenty lub len % frame_size != 0
 *      - AI2S_ERR_FAIL — błąd IDF
 *
 * @note Funkcja blokuje task (portMAX_DELAY), dopóki DMA nie przyjmie danych.
 *       Dzięki temu naturalnie wymusza backpressure w pipeline (Output Task
 * czeka).
 */
ai2s_err_t ai2s_write(ai2s_t i2s, const void *data, size_t len,
                      size_t *written);

/**
 * @brief Odczytuje dane PCM z I2S (tylko tryb RX - np. I2S DIN).
 *
 * @param[in] i2s Uchwyt.
 * @param[out] out Bufor docelowy.
 * @param[in] len Rozmiar do odczytania. MUSI być wielokrotnością frame_size.
 * @param[out] read Ile bajtów faktycznie odczytano.
 */
ai2s_err_t ai2s_read(ai2s_t i2s, void *out, size_t len, size_t *read);

/**
 * @brief Pobiera migawkę diagnostyki.
 */
ai2s_err_t ai2s_get_diag(ai2s_t i2s, ai2s_diag_t *out);

/**
 * @brief Zeruje liczniki diagnostyczne.
 */
ai2s_err_t ai2s_reset_diag(ai2s_t i2s);

/**
 * @brief Zamienia kod błędu na string.
 */
const char *ai2s_err_to_str(ai2s_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* AI2S_H */
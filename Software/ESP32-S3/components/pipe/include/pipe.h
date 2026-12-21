/**
 * @file pipe.h
 * @brief Publiczne API potoku przetwarzania audio (IN -> DEC -> OUT).
 */

#ifndef PIPE_H
#define PIPE_H

#include "abuf.h"
#include "adec.h"
#include "ai2s.h"
#include "pipe_config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Deklaracje wyprzedzające uchwytów źródeł (bez cyklu #include z asrc_*.h) */
typedef struct asrc_tcp_ctx *asrc_tcp_t;
typedef struct asrc_radio_ctx *asrc_radio_t;

#define PIPE_META_MAX_LEN 64U
#define PIPE_META_TITLE_SET (1U << 0)
#define PIPE_META_ARTIST_SET (1U << 1)

#define PIPE_STORAGE_SIZE (56U * 1024U)

typedef struct {
  uint8_t _opaque[PIPE_STORAGE_SIZE];
} __attribute__((aligned(8))) pipe_handle_storage_t;

typedef struct pipe_s *pipe_t;

typedef enum {
  PIPE_OK = 0,
  PIPE_ERR_INVALID_ARG = -1,
  PIPE_ERR_NO_MEM = -2,
  PIPE_ERR_STATE = -3,
  PIPE_ERR_TIMEOUT = -4,
  PIPE_ERR_FAIL = -5,
} pipe_err_t;

typedef enum {
  PIPE_STATE_IDLE = 0,
  PIPE_STATE_STOPPED,
  PIPE_STATE_PAUSED,
  PIPE_STATE_BUFFERING,
  PIPE_STATE_RUNNING,
  PIPE_STATE_ERROR,
} pipe_state_t;

typedef enum {
  PIPE_EVT_STATE_CHANGED = 0,
  PIPE_EVT_FORMAT_CHANGED,
  PIPE_EVT_META_CHANGED,
  PIPE_EVT_EOS,
  PIPE_EVT_ERROR,
} pipe_evt_id_t;

typedef struct {
  char title[PIPE_META_MAX_LEN];
  char artist[PIPE_META_MAX_LEN];
  uint8_t mask; /* PIPE_META_TITLE_SET | PIPE_META_ARTIST_SET */
} pipe_meta_t;

typedef struct {
  pipe_evt_id_t id;
  pipe_state_t state;
  pipe_err_t err;
  adec_info_t info; /* Aktualne dla STATE_CHANGED / FORMAT_CHANGED */
  pipe_meta_t meta; /* Aktualne dla META_CHANGED */
} pipe_evt_t;

typedef void (*pipe_on_evt_cb_t)(void *user_ctx, const pipe_evt_t *evt);

typedef enum {
  PIPE_SRC_NONE = 0,
  PIPE_SRC_TCP_STREAM,
  PIPE_SRC_NET_RADIO,
  PIPE_SRC_I2S_DIN,
} pipe_src_id_t;

typedef struct {
  pipe_src_id_t src_id;
  union {
    struct {
      char host[64];
      uint16_t port;
      uint32_t total_bytes;  /* 0 = nieznana długość pliku */
      uint32_t start_offset; /* Zwykle 0 */
    } tcp_stream;
    struct {
      char url[256];
    } net_radio;
  } args;

  adec_codec_t codec;
  bool codec_auto; /* Dla NET_RADIO: true = autodetekcja z Content-Type */
  bool is_raw_pcm;
  ai2s_audio_cfg_t pcm_cfg; /* Wymagane wyłącznie gdy is_raw_pcm == true */
} pipe_src_cfg_t;

typedef struct {
  /* Uchwyty komponentów utworzonych przez warstwę wyższą (pożyczone) */
  ai2s_t i2s_tx;
  adec_t dec;
  abuf_t buf_cmp;
  abuf_t buf_pcm;

  /* Uchwyty dostępnych źródeł wejściowych */
  asrc_tcp_t src_tcp;
  asrc_radio_t src_radio; /* Opcjonalnie NULL, dopóki nie używasz NET_RADIO */
  ai2s_t i2s_rx;          /* Opcjonalnie NULL, dopóki nie używasz I2S DIN */

  /* Pojemności przekazanych buforów (potrzebne przy abuf_reinit i progu prebuf)
   */
  size_t cmp_buf_bytes;
  size_t pcm_buf_bytes;
  size_t prebuffer_bytes;

  pipe_on_evt_cb_t on_evt;
  void *user_ctx;
} pipe_cfg_t;

pipe_err_t pipe_init(pipe_handle_storage_t *storage, const pipe_cfg_t *cfg,
                     pipe_t *out);
pipe_err_t pipe_destroy(pipe_t p);

pipe_err_t pipe_start(pipe_t p);
pipe_err_t pipe_stop(pipe_t p);

/* API komend odtwarzania */
pipe_err_t pipe_cmd_play(pipe_t p, const pipe_src_cfg_t *cfg);
pipe_err_t pipe_cmd_stop(pipe_t p);
pipe_err_t pipe_cmd_pause(pipe_t p);
pipe_err_t pipe_cmd_resume(pipe_t p);

typedef struct {
  pipe_state_t state;
  uint32_t tracks_played;
  uint32_t eos_cnt;
  uint32_t src_err_cnt;
  uint32_t dec_err_cnt;
  uint32_t pcm_underruns;

  abuf_diag_t buf_cmp_diag;
  abuf_diag_t buf_pcm_diag;
  adec_diag_t dec_diag;
  ai2s_diag_t i2s_diag;
} pipe_diag_t;

pipe_err_t pipe_get_diag(pipe_t p, pipe_diag_t *out);
pipe_err_t pipe_reset_diag(pipe_t p);

const char *pipe_err_to_str(pipe_err_t err);
const char *pipe_state_to_str(pipe_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* PIPE_H */
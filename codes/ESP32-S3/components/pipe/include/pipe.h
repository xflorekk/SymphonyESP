/**
 * @file pipe.h
 */

#ifndef PIPE_H
#define PIPE_H

#include "pipe_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PIPE_STORAGE_SIZE (64 * 1024)

typedef struct {
  uint8_t _opaque[PIPE_STORAGE_SIZE];
} __attribute__((aligned(8))) pipe_handle_storage_t;

typedef struct pipe_s *pipe_t;

typedef enum {
  PIPE_OK = 0,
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
} pipe_evt_id_t;

typedef struct {

} pipe_evt_t;

typedef void (*pipe_on_evt_cb_t)(void *user_ctx, const pipe_evt_t *evt);

typedef enum {
  PIPE_SRC_TCP_STREAM = 0,
  PIPE_SRC_NET_RADIO = 1,
  PIPE_SRC_I2S_DIN = 2,
  PIPE_SRC_NONE = 3,
} pipe_src_id_t;

typedef struct {
  pipe_src_id_t src_id;
  union {
    struct {
      char host[64];
      uint32_t port;
    } tcp_stream;
    struct {
      char url[256];
    } net_radio;
  } args;

  // adec_codec_t codec;
  bool is_raw_pcm;
  // konfig pcm (bits, channels, sample rate, tylko dla is_raw_pcm == true)
} pipe_src_cfg_t;

typedef struct {
  // pipe musi znać kontekst źródeł

  // pipe musi znać albo konfigurację komponentów ai2s, abuf, adec albo musi
  // mieć ich uchwyty
  pipe_on_evt_cb_t on_evt;
  void *user_ctx;
} pipe_cfg_t;

pipe_err_t pipe_init(pipe_handle_storage_t *storage, const pipe_cfg_t *cfg,
                     pipe_t *out);

pipe_err_t pipe_destroy(pipe_t p);

pipe_err_t pipe_start(pipe_t p);

pipe_err_t pipe_stop(pipe_t p);

/* API CMDs */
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
  // diagnostyka komponentów
} pipe_diag_t;

pipe_err_t pipe_get_diag(pipe_t p, pipe_diag_t *out);

pipe_err_t pipe_reset_diag(pipe_t p);

const char *pipe_err_to_str(pipe_err_t err);

const char *pipe_state_to_str(pipe_state_t state);

#ifdef __cplusplus
}
#endif

#endif
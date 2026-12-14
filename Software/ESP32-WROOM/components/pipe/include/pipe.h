/**
 * @file pipe.h
 */
#ifndef PIPE_H
#define PIPE_H

#include "abuf.h"
#include "ai2s.h"
#include "pipe_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#define PIPE_STORAGE_SIZE (16 * 1024)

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
  PIPE_STATE_INIT = 0,
  PIPE_STATE_IDLE,
  PIPE_STATE_STOPPED,
  PIPE_STATE_PAUSED,
  PIPE_STATE_BUFFERING,
  PIPE_STATE_RUNNING,
  PIPE_STATE_ERROR,
} pipe_state_t;

typedef enum {
  PIPE_EVT_STATE_CHANGED = 0,
  PIPE_EVT_FORMAT_CHANGED,
  PIPE_EVT_ERROR,
} pipe_evt_id_t;

typedef struct {
  uint32_t sample_rate;
  uint8_t bits;
  uint8_t channels;
} pipe_format_t;

typedef enum {
  PIPE_ERR_CODE_OK = 0,
  PIPE_ERR_CODE_FAIL = -1,
} pipe_err_code_t;

typedef struct {
  pipe_evt_id_t id;
  union {
    pipe_state_t state;
    pipe_format_t format;
    pipe_err_code_t err;
  } args;
} pipe_evt_t;

typedef void (*pipe_on_evt_cb_t)(void *user_ctx, const pipe_evt_t *evt);

typedef struct {
  ai2s_t i2s_tx;
  abuf_t buf_pcm;

  size_t prebuf_bytes;

  pipe_on_evt_cb_t on_evt;
  void *user_ctx;
} pipe_cfg_t;

/* API */
pipe_err_t pipe_init(pipe_handle_storage_t *storage, const pipe_cfg_t *cfg,
                     pipe_t *out);

pipe_err_t pipe_destroy(pipe_t pipe);

pipe_err_t pipe_system_start(pipe_t p);

pipe_err_t pipe_system_stop(pipe_t p);

pipe_err_t pipe_cmd_play(pipe_t p, const pipe_format_t *cfg);

pipe_err_t pipe_cmd_pause(pipe_t p);

pipe_err_t pipe_cmd_stop(pipe_t p);

typedef struct {
  abuf_diag_t buf_pcm_diag;
  ai2s_diag_t i2s_tx_diag;
  pipe_state_t state;
  uint32_t underruns;
} pipe_diag_t;

pipe_err_t pipe_get_state(pipe_t pipe, pipe_state_t *out);

pipe_err_t pipe_get_diag(pipe_t p, pipe_diag_t *out);

pipe_err_t pipe_reset_diag(pipe_t p);

const char *pipe_err_to_str(pipe_err_t err);

const char *pipe_state_to_str(pipe_state_t state);

void pipe_on_a2dp_data_cb(void *ctx, const uint8_t *data, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* PIPE_H */

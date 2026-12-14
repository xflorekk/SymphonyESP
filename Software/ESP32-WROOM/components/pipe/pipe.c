/**
 * @file pipe.c
 */
#include "pipe.h"
#include "abuf.h"
#include "ai2s.h"
#include "include/pipe.h"
#include "pipe_config.h"

struct pipe_s {};

_Static_assert();

typedef enum {

} pipe_cmd_id_t;

typedef struct {

} pipe_cmd_t;

/* Helpers */

static void set_state(pipe_t p, pipe_state_t new) {}

/* Handlers */

static void handle_cmd(pipe_t p, pipe_cmd_t *cmd) {}

/* main PIPE task */

static void pipe_task(void *arg) {

  // startup
  // kolejka
  // do work
  // cleanup
}

/* API */

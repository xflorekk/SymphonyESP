/**
 * @file ctrl_srv.c
 *
 * @note TCP server.
 */
#include "ctrl_srv.h"

#define SRV_SELECT_TIMEOUT_MS 1000
#define SRV_SELECT_TMP_SIZE 512

typedef struct {
  int fd;
  bool in_use;
  bool discarding;
  char rx_buf[CTRL_SRV_RX_BUF_SIZE];
  TickType_t last_activity;
} ctrl_cli_t;

struct ctrl_srv_s {
  ctrl_srv_cfg_t cfg;

  StackType_t task_stack[CTRL_SRV_TASK_STACK / sizeof(StackType_t)];
  StaticTask_t task_tcb;
  TaskHandle_t task_h;

  StaticSemaphore_t lock_buf;
  SemaphoreHandle_t lock;

  StaticSemaphore_t stopped_buf;
  SemaphoreHandle_t stopped_sem;

  volatile bool running;
  int listen_fd;
  ctrl_cli_t cli[CTRL_SRV_MAX_CLIENTS];

  ctrl_srv_diag_t diag;
};

_Static_assert(sizeof(struct ctrl_srv_s) <= CTRL_SRV_STORAGE_SIZE,
               "increase CTRL_SRV_STORAGE_SIZE");

/* Helper functions */

static int find_free_locked(ctrl_srv_t srv) {}

static int find_by_fd_locked(ctrl_srv_t srv, int fd) {}

static void append_rx_locked(ctrl_srv_t srv, int idx, const char *data) {}

static int extract_line_locked(ctrl_srv_t srv, int idx, char *out,
                               size_t out_size);
/**
 * @file app.c
 * @note APP - mediator
 * has control (uses API) over following components:
 * - TODO:WIFI (wifi API)
 * - TODO:CTRL (srv/uart)
 * - TODO:PIPELINE (pipeline API)
 */

#include "app.h"
#include "app_config.h"
#include "app_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "portmacro.h"
#include <stdatomic.h>
#include <string.h>

/**
 * @brief Private APP struct definition
 */
struct app_s {
  /* TODO: na etapie dodawania komponentów utworzyć pola z uchwytami*/

  _Atomic app_state_id_t state;

  /* Queues and static buffers */
  StaticQueue_t cmd_q_buf;
  uint8_t cmd_q_storage[APP_CMD_QUEUE_LEN * sizeof(app_cmd_t)];
  QueueHandle_t cmd_q;

  StaticQueue_t evt_q_buf;
  uint8_t evt_q_storage[APP_EVT_QUEUE_LEN * sizeof(app_evt_t)];
  QueueHandle_t evt_q;

  QueueSetHandle_t qset;

  /* Task and its static stack*/
  StaticTask_t task_tcb;
  StackType_t task_stack[APP_TASK_STACK / (sizeof(StackType_t))];
  TaskHandle_t task_h;

  /* Diagnostics*/
  app_diag_t diag;
};

_Static_assert(sizeof(struct app_s) <= APP_STORAGE_SIZE,
               "increase APP_STORAGE_SIZE");

/*
 * 1. Helper functions
 */

/*
 * 2. Handlers for commands and events
 */
static void handle_cmd(app_t app, const app_cmd_t *cmd) {}

static void handle_evt(app_t app, const app_evt_t *evt) {}

/*
 * 3. Task Main Loop
 */
static void app_task(void *arg) { app_t app = (app_t)arg; }

/*
 * 4. Public API
 */

/*
 * 5. Handlers ...
 */
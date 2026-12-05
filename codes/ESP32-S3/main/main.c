#include "app.h"
#include "app_config.h"
#include "app_proto.h"
#include <stdio.h>
#include <string.h>

void app_main(void) {
  app_cfg_t cfg = {
      .cmd_queue_len = 8,
      .evt_queue_len = 8,
      .task_stack = 4096,
      .task_prio = 5,
      .task_core = 0,
  };
  app_t app = NULL;
  if (app_create(&cfg, &app) != APP_OK) {
    printf("Failed to create APP\n");
    return;
  }

  // Test 1: Wysyłamy komendę przez API (symulacja ctrl_uart/ctrl_srv)
  const char *json = "{\"id\": 100, \"cmd\": \"status\"}";
  app_cmd_t cmd;
  if (app_proto_parse_line(json, strlen(json), APP_ORIGIN_SRV, 5, &cmd) ==
      APP_PROTO_OK) {
    app_send_cmd(app, &cmd, 100);
  }

  // Test 2: Wysyłamy komendę bezpośrednio do kolejki (symulacja ctrl_srv)
  const char *json2 = "{\"id\": 101, \"cmd\": \"play_tcp\", \"host\": "
                      "\"1.1.1.1\", \"port\": 80}";
  app_cmd_t cmd2;
  if (app_proto_parse_line(json2, strlen(json2), APP_ORIGIN_UART, -1, &cmd2) ==
      APP_PROTO_OK) {
    xQueueSend(app_get_cmd_queue(app), &cmd2, 100);
  }

  // Test 3: Symulacja zdarzenia z pipeline (np. wchodzimy w stan PLAYING)
  app_evt_t evt = {.id = APP_EVT_PIPE_STATE_CHANGED};
  evt.data.pipe.state = PIPE_STATE_RUNNING;
  xQueueSend(app_get_evt_queue(app), &evt, 100);

  vTaskDelay(pdMS_TO_TICKS(1000)); // Dajemy czas taskowi APP na przetworzenie
  printf("Final APP state: %d\n", app_get_state(app));

  app_destroy(app);
}
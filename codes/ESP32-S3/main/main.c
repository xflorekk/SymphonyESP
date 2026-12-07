#include "app.h"

static app_t app = NULL;

static app_handle_storage_t app_storage;

void app_main(void) {
  app_cfg_t app_cfg;
  if (app_init(&app_storage, &app_cfg, &app) != APP_OK) {
    return;
  }

  app_start_system(app);
}
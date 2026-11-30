#include "tests.h"
#include <esp_log.h>
#include <nvs_flash.h>

void app_main(void) {
  // NVS jest potrzebne dla WiFi / ewentualnych ustawień audio
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  ESP_LOGI("main", "Uruchamiam pakiet testów...");
  // Wywołanie testów z komponentu
  run_all_tests();

  ESP_LOGI("main", "Testy zakończone.");
}
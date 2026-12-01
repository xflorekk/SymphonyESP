<<<<<<< HEAD
=======
#include "adec.h"
>>>>>>> b970822aed5b051b579a7e37264430141beb0599
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "unity.h"

<<<<<<< HEAD

void app_main(void) {
=======
void app_main(void) {
  adec_init();
>>>>>>> b970822aed5b051b579a7e37264430141beb0599
  vTaskDelay(pdMS_TO_TICKS(1000));

  UNITY_BEGIN();
  unity_run_all_tests();
  UNITY_END();
}
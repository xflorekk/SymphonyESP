#include "unity.h"
#include "wifi.h"
#include <string.h>

/* Helper function */

static wifi_cfg_t create_test_config(void) {
  wifi_cfg_t cfg = {.ssid = "TestNetwork",
                    .password = "TestPassword",
                    .mode = WIFI_MODE_STA,
                    .ps = WIFI_PS_NONE,
                    .max_retry = 3,
                    .auto_reconnect = true,
                    .on_event = NULL,
                    .user_ctx = NULL};

  return cfg;
}

/* Initialization tests */

TEST_CASE("WiFi initialization with valid config", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));
  TEST_ASSERT_NOT_NULL(wifi);
  TEST_ASSERT_EQUAL_INT(WIFI_STATE_IDLE, wifi_get_state(wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_destroy(wifi));
}

TEST_CASE("WiFi initialization with NULL arguments", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(NULL, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(&storage, NULL, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(&storage, &cfg, NULL));
}

TEST_CASE("WiFi initialization with empty SSID", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  cfg.ssid[0] = '\0';

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(&storage, &cfg, &wifi));
}

TEST_CASE("WiFi initialization with too long SSID", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  memset(cfg.ssid, 'A', 33);
  cfg.ssid[33] = '\0';

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(&storage, &cfg, &wifi));
}

TEST_CASE("WiFi initialization with maximum SSID length", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  memset(cfg.ssid, 'A', 32);
  cfg.ssid[32] = '\0';

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));
  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_destroy(wifi));
}

TEST_CASE("WiFi initialization with invalid mode", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  cfg.mode = WIFI_MODE_AP;

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(&storage, &cfg, &wifi));
}

TEST_CASE("WiFi initialization with invalid power save mode", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  cfg.ps = (wifi_ps_type_t)(WIFI_PS_MAX_MODEM + 1);

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_init(&storage, &cfg, &wifi));
}

/* Destroy tests */

TEST_CASE("WiFi destroy with valid handle", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));
  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_destroy(wifi));
}

TEST_CASE("WiFi destroy with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_destroy(NULL));
}

/* Start and stop tests */

TEST_CASE("WiFi start with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_start(NULL));
}

TEST_CASE("WiFi stop with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_stop(NULL));
}

TEST_CASE("WiFi stop before start", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_stop(wifi));
  TEST_ASSERT_EQUAL_INT(WIFI_STATE_IDLE, wifi_get_state(wifi));

  wifi_destroy(wifi);
}

/* Connection tests */

TEST_CASE("WiFi connect with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_connect(NULL));
}

TEST_CASE("WiFi connect before start", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_FAIL, wifi_connect(wifi));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi disconnect with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_disconnect(NULL));
}

TEST_CASE("WiFi disconnect before start", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_FAIL, wifi_disconnect(wifi));

  wifi_destroy(wifi);
}

/* Credentials tests */

TEST_CASE("WiFi set valid credentials", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(
      WIFI_OK, wifi_set_credentials(wifi, "NewNetwork", "NewPassword"));

  TEST_ASSERT_EQUAL_INT(WIFI_STATE_IDLE, wifi_get_state(wifi));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set credentials with NULL arguments", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_credentials(NULL, "Network", "Password"));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_credentials(wifi, NULL, "Password"));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_credentials(wifi, "Network", NULL));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set credentials with empty SSID", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_credentials(wifi, "", "Password"));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set credentials with too long SSID", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  char ssid[34];

  memset(ssid, 'A', 33);
  ssid[33] = '\0';

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_credentials(wifi, ssid, "Password"));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set credentials with too long password", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  char password[66];

  memset(password, 'A', 65);
  password[65] = '\0';

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_credentials(wifi, "Network", password));

  wifi_destroy(wifi);
}

/* WiFi mode tests */

TEST_CASE("WiFi set valid mode", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_set_mode(wifi, WIFI_MODE_STA));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set invalid mode", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_mode(wifi, WIFI_MODE_AP));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set mode with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_set_mode(NULL, WIFI_MODE_STA));
}

/* Power save tests */

TEST_CASE("WiFi set valid power save modes", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_set_ps(wifi, WIFI_PS_NONE));
  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_set_ps(wifi, WIFI_PS_MIN_MODEM));
  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_set_ps(wifi, WIFI_PS_MAX_MODEM));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set invalid power save mode", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(
      WIFI_ERR_INVALID_ARG,
      wifi_set_ps(wifi, (wifi_ps_type_t)(WIFI_PS_MAX_MODEM + 1)));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi set power save mode with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_set_ps(NULL, WIFI_PS_NONE));
}

/* State tests */

TEST_CASE("WiFi get initial state", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_STATE_IDLE, wifi_get_state(wifi));

  wifi_destroy(wifi);
}

TEST_CASE("WiFi get state with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_STATE_IDLE, wifi_get_state(NULL));
}

/* IP address tests */

TEST_CASE("WiFi get IP before connection", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  char ip[16] = "192.168.1.1";

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_FAIL, wifi_get_ip(wifi, ip, sizeof(ip)));

  TEST_ASSERT_EQUAL_STRING("", ip);

  wifi_destroy(wifi);
}

TEST_CASE("WiFi get IP with invalid arguments", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  char ip[16];

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_get_ip(NULL, ip, sizeof(ip)));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG,
                        wifi_get_ip(wifi, NULL, sizeof(ip)));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_get_ip(wifi, ip, 0));

  wifi_destroy(wifi);
}

/* RSSI tests */

TEST_CASE("WiFi get RSSI with invalid arguments", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  int8_t rssi = 0;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_get_rssi(NULL, &rssi));

  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_get_rssi(wifi, NULL));

  wifi_destroy(wifi);
}

/* Diagnostic tests */

TEST_CASE("WiFi initial diagnostic counters", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  wifi_diag_t diag = wifi_get_diag(wifi);

  TEST_ASSERT_EQUAL_UINT32(0, diag.connect_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.disconnect_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.reconnect_cnt);
  TEST_ASSERT_EQUAL_UINT8(0, diag.got_ip_cnt);
  TEST_ASSERT_EQUAL_INT8(0, diag.rssi);

  wifi_destroy(wifi);
}

TEST_CASE("WiFi get diagnostics with NULL handle", "[wifi]") {
  wifi_diag_t diag = wifi_get_diag(NULL);

  TEST_ASSERT_EQUAL_UINT32(0, diag.connect_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.disconnect_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.reconnect_cnt);
  TEST_ASSERT_EQUAL_UINT8(0, diag.got_ip_cnt);
  TEST_ASSERT_EQUAL_INT8(0, diag.rssi);
}

TEST_CASE("WiFi reset diagnostics with valid handle", "[wifi]") {
  wifi_handle_storage_t storage;
  wifi_cfg_t cfg = create_test_config();
  wifi_t wifi = NULL;

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_init(&storage, &cfg, &wifi));

  TEST_ASSERT_EQUAL_INT(WIFI_OK, wifi_reset_diag(wifi));

  wifi_diag_t diag = wifi_get_diag(wifi);

  TEST_ASSERT_EQUAL_UINT32(0, diag.connect_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.disconnect_cnt);
  TEST_ASSERT_EQUAL_UINT32(0, diag.reconnect_cnt);
  TEST_ASSERT_EQUAL_UINT8(0, diag.got_ip_cnt);
  TEST_ASSERT_EQUAL_INT8(0, diag.rssi);

  wifi_destroy(wifi);
}

TEST_CASE("WiFi reset diagnostics with NULL handle", "[wifi]") {
  TEST_ASSERT_EQUAL_INT(WIFI_ERR_INVALID_ARG, wifi_reset_diag(NULL));
}
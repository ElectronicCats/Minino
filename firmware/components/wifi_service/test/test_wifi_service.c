/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Host tests for wifi_service: the driver buffers each boot gets, and the
 * bring-up, teardown and mode paths that share that state.
 */

#include <string.h>

#include "unity.h"
#include "wifi_service.h"

/* ----------------------------------------------------------- driver mock */

static struct {
  int init_calls, deinit_calls, start_calls, stop_calls, set_mode_calls;
  wifi_init_config_t last_cfg;
  esp_err_t init_ret, stop_ret;
  wifi_mode_t mode;
  char trace[64]; /* call order of the mode switch: i/d/s/t/m */
  int sta_created, ap_created;
  bool sta_exists;
} m;

static void trace(char c) {
  size_t n = strlen(m.trace);
  if (n + 1 < sizeof(m.trace)) {
    m.trace[n] = c;
  }
}

const char* esp_err_to_name(esp_err_t err) {
  (void) err;
  return "mock";
}
esp_err_t esp_wifi_init(const wifi_init_config_t* config) {
  m.init_calls++;
  m.last_cfg = *config;
  trace('i');
  return m.init_ret;
}
esp_err_t esp_wifi_deinit(void) {
  m.deinit_calls++;
  trace('d');
  return ESP_OK;
}
esp_err_t esp_wifi_start(void) {
  m.start_calls++;
  trace('s');
  return ESP_OK;
}
esp_err_t esp_wifi_stop(void) {
  m.stop_calls++;
  trace('t');
  return m.stop_ret;
}
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) {
  m.set_mode_calls++;
  m.mode = mode;
  trace('m');
  return ESP_OK;
}
esp_err_t esp_wifi_get_mode(wifi_mode_t* mode) {
  *mode = m.mode;
  return ESP_OK;
}

static int fake_netif;
esp_err_t esp_netif_init(void) {
  return ESP_OK;
}
esp_err_t esp_event_loop_create_default(void) {
  return ESP_OK;
}
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* if_key) {
  if (!strcmp(if_key, "WIFI_STA_DEF") && m.sta_exists) {
    return (esp_netif_t*) &fake_netif;
  }
  return NULL;
}
esp_netif_t* esp_netif_create_default_wifi_sta(void) {
  m.sta_created++;
  m.sta_exists = true;
  return (esp_netif_t*) &fake_netif;
}
esp_netif_t* esp_netif_create_default_wifi_ap(void) {
  m.ap_created++;
  return (esp_netif_t*) &fake_netif;
}

static bool guard_result;
static bool guard(void) {
  return guard_result;
}

void setUp(void) {
  /* The service is a singleton: bring it back to a cold boot. */
  wifi_service_deinit();
  wifi_service_set_init_guard(NULL);
  wifi_service_set_lean_buffers(false);
  memset(&m, 0, sizeof(m));
}

void tearDown(void) {}

/* ------------------------------------------------------- driver buffers */

static void test_normal_boot_keeps_sdkconfig_buffers(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(1, m.init_calls);
  TEST_ASSERT_EQUAL(MOCK_STATIC_RX, m.last_cfg.static_rx_buf_num);
  TEST_ASSERT_EQUAL(MOCK_DYNAMIC_RX, m.last_cfg.dynamic_rx_buf_num);
  TEST_ASSERT_EQUAL(MOCK_DYNAMIC_TX, m.last_cfg.dynamic_tx_buf_num);
}

static void test_sdr_boot_gets_minimum_buffers(void) {
  wifi_service_set_lean_buffers(true);
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(2, m.last_cfg.static_rx_buf_num);
  TEST_ASSERT_EQUAL(4, m.last_cfg.dynamic_rx_buf_num);
  TEST_ASSERT_EQUAL(4, m.last_cfg.dynamic_tx_buf_num);
}

static void test_nvs_cookie_off_in_both_boots(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(0, m.last_cfg.nvs_enable);
  wifi_service_deinit();
  wifi_service_set_lean_buffers(true);
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(0, m.last_cfg.nvs_enable);
}

/* Apps take the driver down and up again many times in one boot (BLE,
   radio_lease): every re-init has to size the buffers the same way. */
static void test_reinit_keeps_the_boot_choice(void) {
  wifi_service_set_lean_buffers(true);
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  wifi_service_deinit();
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_NULL));
  TEST_ASSERT_EQUAL(2, m.init_calls);
  TEST_ASSERT_EQUAL(2, m.last_cfg.static_rx_buf_num);

  wifi_service_deinit();
  wifi_service_set_lean_buffers(false);
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_NULL));
  TEST_ASSERT_EQUAL(MOCK_STATIC_RX, m.last_cfg.static_rx_buf_num);
}

/* ------------------------------------------------------------- bring-up */

static void test_guard_veto_skips_the_driver(void) {
  guard_result = false;
  wifi_service_set_init_guard(guard);
  TEST_ASSERT_FALSE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(0, m.init_calls);
  TEST_ASSERT_FALSE(wifi_service_is_up_get());

  guard_result = true;
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(1, m.init_calls);
}

static void test_second_init_does_not_reinit_the_driver(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_AP));
  TEST_ASSERT_EQUAL(1, m.init_calls);
  TEST_ASSERT_TRUE(wifi_service_is_up_get());
}

static void test_failed_driver_init_leaves_it_down(void) {
  m.init_ret = ESP_FAIL;
  TEST_ASSERT_FALSE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_FALSE(wifi_service_is_up_get());

  m.init_ret = ESP_OK;
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_TRUE(wifi_service_is_up_get());
}

/* ------------------------------------------------------------- teardown */

static void test_deinit_stops_and_deinits_once(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  m.trace[0] = '\0';
  TEST_ASSERT_TRUE(wifi_service_deinit());
  TEST_ASSERT_EQUAL_STRING("td", m.trace);
  TEST_ASSERT_FALSE(wifi_service_is_up_get());

  /* Already down: no driver call (deinit on a never-inited driver aborts). */
  TEST_ASSERT_TRUE(wifi_service_deinit());
  TEST_ASSERT_EQUAL_STRING("td", m.trace);
}

/* ---------------------------------------------------------- mode switch */

static void test_set_mode_needs_the_driver_up(void) {
  TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                    wifi_service_set_mode(WIFI_MODE_NULL));
  TEST_ASSERT_EQUAL(0, m.set_mode_calls);
}

static void test_set_mode_rejects_unknown_modes(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, wifi_service_set_mode(WIFI_MODE_NAN));
  TEST_ASSERT_EQUAL(0, m.set_mode_calls);
}

/* The analyzer path: NULL mode for promiscuous capture. The driver must end
   up started, or promiscuous mode receives nothing. */
static void test_set_mode_null_restarts_the_driver(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  m.trace[0] = '\0';
  TEST_ASSERT_EQUAL(ESP_OK, wifi_service_set_mode(WIFI_MODE_NULL));
  TEST_ASSERT_EQUAL_STRING("tms", m.trace);
  TEST_ASSERT_EQUAL(WIFI_MODE_NULL, wifi_service_mode_get());
  TEST_ASSERT_FALSE(wifi_service_is_sta_get());
  TEST_ASSERT_FALSE(wifi_service_is_ap_get());
}

static void test_set_mode_reports_a_failed_stop(void) {
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  m.stop_ret = ESP_FAIL;
  TEST_ASSERT_EQUAL(ESP_FAIL, wifi_service_set_mode(WIFI_MODE_AP));
  TEST_ASSERT_EQUAL(0, m.set_mode_calls);
}

static void test_mode_getters_follow_the_driver(void) {
  TEST_ASSERT_EQUAL(WIFI_MODE_NULL, wifi_service_mode_get()); /* down */
  TEST_ASSERT_TRUE(wifi_service_init(WIFI_MODE_STA));
  TEST_ASSERT_EQUAL(ESP_OK, wifi_service_set_mode(WIFI_MODE_APSTA));
  TEST_ASSERT_TRUE(wifi_service_is_sta_get());
  TEST_ASSERT_TRUE(wifi_service_is_ap_get());
  /* An app that calls esp_wifi_set_mode() itself is still seen. */
  esp_wifi_set_mode(WIFI_MODE_AP);
  TEST_ASSERT_FALSE(wifi_service_is_sta_get());
  TEST_ASSERT_TRUE(wifi_service_is_ap_get());
}

/* --------------------------------------------------------------- netifs */

static void test_sta_netif_is_created_once(void) {
  TEST_ASSERT_NOT_NULL(wifi_service_netif_sta());
  TEST_ASSERT_NOT_NULL(wifi_service_netif_sta());
  TEST_ASSERT_EQUAL(1, m.sta_created);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_normal_boot_keeps_sdkconfig_buffers);
  RUN_TEST(test_sdr_boot_gets_minimum_buffers);
  RUN_TEST(test_nvs_cookie_off_in_both_boots);
  RUN_TEST(test_reinit_keeps_the_boot_choice);
  RUN_TEST(test_guard_veto_skips_the_driver);
  RUN_TEST(test_second_init_does_not_reinit_the_driver);
  RUN_TEST(test_failed_driver_init_leaves_it_down);
  RUN_TEST(test_deinit_stops_and_deinits_once);
  RUN_TEST(test_set_mode_needs_the_driver_up);
  RUN_TEST(test_set_mode_rejects_unknown_modes);
  RUN_TEST(test_set_mode_null_restarts_the_driver);
  RUN_TEST(test_set_mode_reports_a_failed_stop);
  RUN_TEST(test_mode_getters_follow_the_driver);
  RUN_TEST(test_sta_netif_is_created_once);
  return UNITY_END();
}

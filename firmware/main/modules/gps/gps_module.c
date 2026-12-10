#include <inttypes.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "stdint.h"

#include "animations_task.h"
#include "driver/uart.h"
#include "general_animations.h"
#include "general_notification.h"
#include "general_radio_selection.h"
#include "gps_hw.h"
#include "gps_module.h"
#include "gps_screens.h"
#include "logs_output.h"
#include "menus_module.h"
#include "modals_module.h"
#include "oled_screen.h"
#include "preferences.h"
#include "soc/uart_pins.h"
#include "task_manager.h"
#include "uart_bridge.h"
#include "wardriving_module.h"

#if defined(CONFIG_GPS_ENABLED)

  #define YEAR_BASE (2000)  // date in GPS starts from 2000

  /* Fallback if uart_bridge_get_config() has no saved buffer size */
  #define GPS_UART0_BRIDGE_BAUD 921600
  #define GPS_UART0_BRIDGE_BUF  1024

static const char* TAG = "gps_module";

static nmea_parser_handle_t nmea_hdl = NULL;
static gps_event_callback_t gps_event_callback = NULL;
static bool is_uart_installed = false;
static bool gps_released_uart0_bridge = false;
static uart_bridge_config_t saved_uart0_bridge_cfg = {0};

  /* External GPS link watchdog. The parser only emits events for sentences with
     a valid checksum, so noise on a floating RXD0 never counts as data. At 1 Hz
     a receiver sends a burst every second; 3 s without any valid sentence means
     the J2 cable was pulled or the module lost power. */
  #define GPS_LINK_TIMEOUT_MS   3000
  #define GPS_LINK_POLL_MS      250
  #define GPS_LINK_STOP_WAIT_MS 1000

static gps_link_callback_t gps_link_callback = NULL;
static TaskHandle_t volatile gps_link_task_handle = NULL;
static volatile bool gps_link_task_stop = false;
static volatile bool gps_link_lost = false;
static volatile int64_t gps_last_sentence_us = 0;
static SemaphoreHandle_t gps_link_mutex = NULL;

static void gps_module_release_uart0_bridge(void) {
  if (!uart_is_driver_installed(UART_NUM_0)) {
    return;
  }
  saved_uart0_bridge_cfg = uart_bridge_get_config();
  /* Divert esp_log away from UART0 before deleting the driver so custom_log
     does not touch an uninstalled UART or write logs onto the external GPS. */
  uart_bridge_set_logs_to_usb();
  ESP_LOGI(TAG, "Releasing UART0 from uart_bridge for external GPS");
  uart_driver_delete(UART_NUM_0);
  gps_released_uart0_bridge = true;
}

static void gps_module_restore_uart0_bridge(void) {
  if (!gps_released_uart0_bridge) {
    return;
  }
  uart_config_t uart_config = saved_uart0_bridge_cfg.uart_config;
  int buf_size = saved_uart0_bridge_cfg.buffer_size;
  if (buf_size <= 0 || uart_config.baud_rate == 0) {
    uart_config = (uart_config_t) {
        .baud_rate = GPS_UART0_BRIDGE_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    buf_size = GPS_UART0_BRIDGE_BUF;
  }
  if (uart_bridge_begin(uart_config, buf_size) == ESP_OK) {
    logs_output_set_output(preferences_get_uchar("logs_output", USB));
    ESP_LOGI(TAG, "Restored uart_bridge on UART0");
  } else {
    ESP_LOGW(TAG, "Failed to restore uart_bridge on UART0");
  }
  gps_released_uart0_bridge = false;
}

void gps_module_check_state();

static void gps_module_notify_link(bool connected) {
  if (gps_link_callback != NULL) {
    gps_link_callback(connected);
  } else if (gps_event_callback == NULL) {
    /* GPS menu data screens (no app callback registered) */
    if (connected) {
      gps_screens_show_waiting_signal();
    } else {
      gps_screens_show_external_disconnected();
    }
  }
}

/* Runs in the NMEA parser task for every valid sentence. */
static void gps_module_link_activity(void) {
  gps_last_sentence_us = esp_timer_get_time();
  if (!gps_link_lost || gps_link_mutex == NULL) {
    return;
  }
  if (xSemaphoreTake(gps_link_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return;
  }
  if (gps_link_lost) {
    gps_link_lost = false;
    ESP_LOGI(TAG, "External GPS data resumed");
    /* Force a full redraw on the next GPS_UPDATE */
    gps_screens_reset_cache();
    gps_module_notify_link(true);
  }
  xSemaphoreGive(gps_link_mutex);
}

static void gps_module_link_watchdog_task(void* arg) {
  (void) arg;
  while (!gps_link_task_stop) {
    vTaskDelay(pdMS_TO_TICKS(GPS_LINK_POLL_MS));
    if (gps_link_task_stop || gps_link_lost) {
      continue;
    }
    int64_t silent_ms = (esp_timer_get_time() - gps_last_sentence_us) / 1000;
    if (silent_ms < GPS_LINK_TIMEOUT_MS) {
      continue;
    }
    if (xSemaphoreTake(gps_link_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
      continue;
    }
    if (!gps_link_lost && !gps_link_task_stop) {
      gps_link_lost = true;
      ESP_LOGW(TAG, "External GPS silent for %" PRId64 " ms", silent_ms);
      gps_module_notify_link(false);
    }
    xSemaphoreGive(gps_link_mutex);
  }
  gps_link_task_handle = NULL;
  task_manager_delete(NULL);
}

static void gps_module_link_watchdog_start(void) {
  if (gps_link_task_handle != NULL) {
    return;
  }
  if (gps_link_mutex == NULL) {
    gps_link_mutex = xSemaphoreCreateMutex();
    if (gps_link_mutex == NULL) {
      ESP_LOGE(TAG, "Failed to create GPS link mutex");
      return;
    }
  }
  gps_link_lost = false;
  gps_link_task_stop = false;
  /* The grace period starts now: a GPS that was never plugged in is also
     reported once the timeout elapses. */
  gps_last_sentence_us = esp_timer_get_time();
  if (task_manager_create(gps_module_link_watchdog_task, "gps_link",
                          TASK_STACK_SMALL, NULL, TASK_PRIORITY_LOW,
                          (TaskHandle_t*) &gps_link_task_handle) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to create GPS link watchdog");
    gps_link_task_handle = NULL;
  }
}

static void gps_module_link_watchdog_stop(void) {
  gps_link_task_stop = true;
  if (gps_link_task_handle != NULL &&
      !task_manager_wait_exit(&gps_link_task_handle, GPS_LINK_STOP_WAIT_MS)) {
    ESP_LOGE(TAG, "GPS link watchdog did not stop, deleting it");
    task_manager_delete(gps_link_task_handle);
    gps_link_task_handle = NULL;
  }
  gps_link_lost = false;
}

bool gps_module_is_link_lost(void) {
  return gps_link_lost;
}

void gps_module_register_link_cb(gps_link_callback_t callback) {
  gps_link_callback = callback;
}

/**
 * @brief Signal strength levels based on the number of satellites in use
 */
const char* GPS_SIGNAL_STRENGTH[] = {"None", "Weak", "Moderate", "Strong"};

/**
 * @brief Time zones in UTC
 *
 * @note Source: List of UTC offsets
 * https://en.wikipedia.org/wiki/List_of_UTC_offsets
 */
static const float TIME_ZONES[] = {
    -12.0, -11.0, -10.0, -9.5, -9.0, -8.0,  -7.0, -6.0, -5.0, -4.0,
    -3.5,  -3.0,  -2.0,  -1.0, 0.0,  1.0,   2.0,  3.0,  3.5,  4.0,
    4.5,   5.0,   5.5,   5.75, 6.0,  6.5,   7.0,  8.0,  8.75, 9.0,
    9.5,   10.0,  10.5,  11.0, 12.0, 12.75, 13.0, 14.0};
static void gps_module_general_data_input_cb(uint8_t button_name,
                                             uint8_t button_event);
/**
 * @brief GPS Event Handler
 *
 * @param event_handler_arg handler specific arguments
 * @param event_base event base, here is fixed to ESP_NMEA_EVENT
 * @param event_id event id
 * @param event_data event specific arguments
 */
static void gps_event_handler(void* event_handler_arg,
                              esp_event_base_t event_base,
                              int32_t event_id,
                              void* event_data) {
  gps_module_link_activity();
  switch (event_id) {
    case GPS_UPDATE:
      /* update GPS information */
      gps_t* gps = gps_module_get_instance(event_data);
      if (gps == NULL) {
        break;
      }
      if (gps_event_callback != NULL) {
        gps_event_callback(gps);
        return;
      }
      gps_screens_update_handler(gps);
      break;
    case GPS_UNKNOWN:
      /* print unknown statements */
      ESP_LOGW(TAG, "Unknown statement:%s", (char*) event_data);
      break;
    default:
      break;
  }
}

/**
 * @brief GPS Satellites Event Handler
 *
 * @param event_handler_arg handler specific arguments
 * @param event_base event base, here is fixed to ESP_NMEA_EVENT
 * @param event_id event id
 * @param event_data event specific arguments
 *
 * @return void
 */
static void gps_sats_event_handler(void* event_handler_arg,
                                   esp_event_base_t event_base,
                                   int32_t event_id,
                                   void* event_data) {
  switch (event_id) {
    case GPS_UPDATE:
      /* update GPS information */
      (void) gps_module_get_instance(event_data);
      break;
    case GPS_UNKNOWN:
      /* print unknown statements */
      ESP_LOGW(TAG, "Unknown statement:%s", (char*) event_data);
      break;
    default:
      break;
  }
}

/**
 * @brief Reset GPS test
 *
 * @return void
 */
void gps_module_reset_test(void) {
  gps_module_start_scan();
}

/**
 * @brief Start reading the GPS module
 *
 * @return void
 */
void gps_module_start_scan() {
  if (is_uart_installed) {
    return;
  }

  #if !defined(CONFIG_GPS_MODULE_DEBUG)
  esp_log_level_set(TAG, ESP_LOG_NONE);
  #endif

  ESP_LOGI(TAG, "Start reading GPS");

  /* NMEA parser configuration */
  nmea_parser_config_t config = NMEA_PARSER_CONFIG_DEFAULT();

  if (gps_hw_is_external()) {
    // J2 = UART0 (TXD0/RXD0). Bind RXD0 explicitly (RX-only) so ESP-IDF
    // re-enables IOMUX input after uart_driver_delete(UART_NUM_0).
    ESP_LOGI(TAG, "External GPS on UART0 @ %" PRIu32 " baud",
             gps_hw_get_baudrate());
    gps_module_release_uart0_bridge();
    config.uart.uart_port = UART_NUM_0;
    config.uart.tx_pin = UART_PIN_NO_CHANGE;
    config.uart.rx_pin = U0RXD_GPIO_NUM;
    config.uart.baud_rate = gps_hw_get_baudrate();
  }

  gps_screens_reset_cache();

  /* init NMEA parser library */
  nmea_hdl = nmea_parser_init(&config);
  if (nmea_hdl == NULL) {
    ESP_LOGE(TAG, "NMEA parser init failed");
    gps_module_restore_uart0_bridge();
    return;
  }
  is_uart_installed = true;
  /* register event handler for NMEA parser library */
  nmea_parser_add_handler(nmea_hdl, gps_event_handler, NULL);

  if (gps_hw_is_external()) {
    gps_module_link_watchdog_start();
  }

  if (gps_event_callback == NULL) {
    gps_screens_show_waiting_signal();
  }
}

void gps_module_restart_scan(void) {
  if (!is_uart_installed) {
    return;
  }
  gps_event_callback_t saved_cb = gps_event_callback;
  gps_link_callback_t saved_link_cb = gps_link_callback;
  gps_module_stop_read();
  gps_event_callback = saved_cb;
  gps_link_callback = saved_link_cb;
  gps_module_start_scan();
}

/**
 * @brief Stop reading the GPS module
 *
 * @return void
 */
void gps_module_stop_read() {
  if (!is_uart_installed || nmea_hdl == NULL) {
    return;
  }
  is_uart_installed = false;
  ESP_LOGI(TAG, "Stop reading GPS");

  /* Stop the link watchdog before callbacks go away: it may be drawing. */
  gps_module_link_watchdog_stop();

  /* Unregister event handlers first */
  gps_event_callback = NULL;
  gps_link_callback = NULL;
  nmea_parser_remove_handler(nmea_hdl, gps_event_handler);

  /* Now safe to deinit NMEA parser library */
  nmea_parser_deinit(nmea_hdl);
  nmea_hdl = NULL;

  gps_screens_reset_cache();
  gps_module_restore_uart0_bridge();
}

/**
 * @brief Get the signal strength
 *
 * @param gps The GPS module instance
 *
 * @return char*
 */
char* gps_module_get_signal_strength(gps_t* gps) {
  if (gps->sats_in_use == 0) {
    return (char*) GPS_SIGNAL_STRENGTH[0];
  } else if (gps->sats_in_use >= 1 && gps->sats_in_use <= 4) {
    return (char*) GPS_SIGNAL_STRENGTH[1];
  } else if (gps->sats_in_use >= 5 && gps->sats_in_use <= 8) {
    return (char*) GPS_SIGNAL_STRENGTH[2];
  } else {
    return (char*) GPS_SIGNAL_STRENGTH[3];
  }
}

/**
 * @brief Get the GPS module instance
 *
 * @param event_data The event data
 *
 * @return gps_t*
 */
gps_t* gps_module_get_instance(void* event_data) {
  gps_t* gps = (gps_t*) event_data;
  if (!gps)
    return NULL;

  uint16_t year = gps->date.year;
  if (year < 100) {
    year += YEAR_BASE;
  }
  uint8_t month = gps->date.month;
  uint8_t day = gps->date.day;

  uint8_t time_zone = gps_module_get_time_zone();
  float timeZoneValue = TIME_ZONES[time_zone];
  int8_t hour_offset = (int8_t) timeZoneValue;
  int8_t minute_offset = (int8_t) ((timeZoneValue - (float) hour_offset) * 60);

  int16_t hour = (int16_t) gps->tim.hour + hour_offset;
  int16_t minute = (int16_t) gps->tim.minute + minute_offset;

  if (minute < 0) {
    minute += 60;
    hour--;
  } else if (minute >= 60) {
    minute -= 60;
    hour++;
  }

  if (hour < 0) {
    hour += 24;
    day--;
  } else if (hour >= 24) {
    hour -= 24;
    day++;
  }

  uint8_t second = gps->tim.second;
  second = second > 60 ? second - 60 : second;

  gps->tim.hour = (uint8_t) hour;
  gps->tim.minute = (uint8_t) minute;
  gps->tim.second = second;
  gps->date.year = year;
  gps->date.month = month;
  gps->date.day = day;

  ESP_LOGI(TAG,
           "%d/%d/%d %02d:%02d:%02d => "
           " Sats in use: %d"
           " Sats in view: %d"
           " Valid: %s"
           " latitude   = %.05f°N"
           " longitude = %.05f°E"
           " altitude   = %.02fm"
           " speed      = %.02fm/s",
           gps->date.year, gps->date.month, gps->date.day, gps->tim.hour,
           gps->tim.minute, gps->tim.second, gps->sats_in_use,
           gps->sats_in_view, gps->valid ? "true" : "false", gps->latitude,
           gps->longitude, gps->altitude, gps->speed);

  return gps;
}

/**
 * @brief Get the GPS module time zone
 *
 * @return uint8_t
 */
uint8_t gps_module_get_time_zone() {
  uint8_t default_time_zone = 14;  // UTC+0
  uint8_t tz = preferences_get_uint("time_zone", default_time_zone);
  if (tz >= (sizeof(TIME_ZONES) / sizeof(TIME_ZONES[0]))) {
    return default_time_zone;
  }
  return tz;
}

/**
 * @brief Get the full date time
 *
 * @param gps The GPS module instance
 *
 * @return char*
 */
char* get_full_date_time(gps_t* gps) {
  char* date_time = malloc(30);
  snprintf(date_time, 30, "%d-%d-%d %d:%d:%d", gps->date.year, gps->date.month,
           gps->date.day, gps->tim.hour, gps->tim.minute, gps->tim.second);
  return date_time;
}

/**
 * @brief Get the string date time
 *
 * @param gps The GPS module instance
 *
 * @return char*
 */
char* get_str_date_time(gps_t* gps) {
  char* date_time = malloc(30);
  snprintf(date_time, 30, "%d%d%d%d%d%d", gps->date.year, gps->date.month,
           gps->date.day, gps->tim.hour, gps->tim.minute, gps->tim.second);
  return date_time;
}

/**
 * @brief Set the GPS module time zone
 *
 * @param time_zone The time zone
 *
 * @return void
 */
void gps_module_set_time_zone(uint8_t time_zone) {
  preferences_put_uint("time_zone", time_zone);
}

/**
 * @brief Register the GPS module event callback
 *
 * @param callback The callback
 *
 * @return void
 */
void gps_module_register_cb(gps_event_callback_t callback) {
  gps_event_callback = callback;
}

/**
 * @brief Unregister the GPS module event callback
 *
 * @return void
 */
void gps_module_unregister_cb() {
  gps_event_callback = NULL;
  gps_link_callback = NULL;
}

/**
 * @brief On config enter
 *
 * @return void
 */
void gps_module_on_config_enter() {
  gps_screens_show_config();
}

/**
 * @brief On test enter
 *
 * @return void
 */
void gps_module_on_test_enter(void) {
  menus_module_set_app_state(true, gps_module_general_data_input_cb);
  gps_module_reset_test();
}

/**
 * @brief General data run
 *
 * @return void
 */
void gps_module_general_data_run() {
  menus_module_set_app_state(true, gps_module_general_data_input_cb);
  gps_module_start_scan();
}

/**
 * @brief General data input callback
 *
 * @param button_name The button name
 * @param button_event The button event
 *
 * @return void
 */
static void gps_module_general_data_input_cb(uint8_t button_name,
                                             uint8_t button_event) {
  if (button_event != BUTTON_PRESS_DOWN || button_name != BUTTON_LEFT) {
    return;
  }
  gps_module_stop_read();
  menus_module_exit_app();
}

/**
 * @brief GPS states
 *
 * @return const char*
 */
static const char* gps_states[] = {
    "Disabled",
    "Enabled",
};

/**
 * @brief State handler
 *
 * @param state The state
 *
 * @return void
 */
static void state_handler(uint8_t state) {
  if (state) {
    gps_hw_on();
  } else {
    gps_hw_off();
  }
  gsp_hw_save_state();
}

/**
 * @brief GPS settings exit callback
 *
 * @return void
 */
static void gps_settings_exit_cb() {
  if (gps_hw_get_state()) {
    menus_module_set_default_input();
    menus_module_refresh();
  } else {
    menus_module_exit_app();
  }
}

/**
 * @brief GPS settings state menu, function to show the GPS state menu
 *
 * @return void
 */
static void gps_settings_state_menu() {
  general_radio_selection_menu_t state = {0};
  state.banner = "GPS State";
  state.options = gps_states;
  state.options_count = sizeof(gps_states) / sizeof(char*);
  state.current_option = gps_hw_get_state();
  state.select_cb = state_handler;
  state.style = RADIO_SELECTION_OLD_STYLE;
  state.exit_cb = gps_settings_exit_cb;

  general_radio_selection(state);
}

/**
 * @brief Check the GPS state
 *
 * @return void
 */
void gps_module_check_state() {
  if (gps_hw_get_state()) {
    return;
  }

  general_notification_ctx_t notification = {0};
  notification.head = "GPS Disabled";
  notification.body = "Enable it    first";
  notification.duration_ms = 2000;
  general_notification(notification);

  gps_settings_state_menu();
}

/**
 * @brief Reset the GPS state
 *
 * @return void
 */
void gps_module_reset_state() {
  if (gps_hw_get_state() && !preferences_get_bool(GPS_ENABLED_MEM, false)) {
    gps_hw_off();
  }
}

/**
 * @brief Reconfigure GPS with specific option type if GPS is active
 *
 * This function checks if GPS is currently active (UART installed by NMEA
 * parser). If active, it directly configures the GPS options without touching
 * UART. If not active, it uses gps_hw_init_preferences to temporarily configure
 * UART.
 *
 * @param init_type Type of configuration to apply (see enum in gps_hw.h)
 */
void gps_module_reconfigure_options(uint8_t init_type) {
  if (gps_hw_is_external()) {
    ESP_LOGI(TAG, "Skip reconfigure in external GPS mode");
    return;
  }

  // Check if GPS is currently active (NMEA parser has UART installed)
  if (is_uart_installed && nmea_hdl != NULL) {
    // GPS is active, configure directly without touching UART
    ESP_LOGI(TAG, "GPS is active, reconfiguring option type: %d", init_type);
    gps_hw_configure_options(init_type);
  } else {
    // GPS is not active, use init_preferences to temporarily configure UART
    ESP_LOGI(TAG, "GPS is not active, using init_preferences for type: %d",
             init_type);
    gps_hw_init_preferences(init_type);
  }
}

#else  // !CONFIG_GPS_ENABLED

/* A board without GPS (the badges). Only the calls made from outside the GPS
   module are here: the apps that tag their logs with a fix (trackers, drone
   ID, surveillance, warbee, warthread) check gps_hw_get_state() first, which
   is always false, so they never get past it. */
void gps_module_start_scan() {}
void gps_module_stop_read() {}
void gps_module_register_cb(gps_event_callback_t callback) {
  (void) callback;
}
void gps_module_unregister_cb() {}
char* gps_module_get_signal_strength(gps_t* gps) {
  (void) gps;
  return "No GPS";
}
uint8_t gps_module_get_time_zone() {
  return 0;
}

#endif  // CONFIG_GPS_ENABLED

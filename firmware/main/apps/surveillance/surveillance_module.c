// SPDX-License-Identifier: GPL-3.0-or-later
#include "surveillance_module.h"
#include <string.h>
#include "app_manager.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gps_hw.h"
#include "gps_module.h"
#include "keyboard_module.h"
#include "menus_module.h"
#include "oled_screen.h"
#include "preferences.h"
#include "radio_selector.h"
#include "surv_engine.h"
#include "surv_radio.h"
#include "surveillance_detect.h"
#include "surveillance_log.h"
#include "surveillance_screens.h"

#define TAG "surv_app"

// Persisted mux phase for "Scan All". On the ESP32-C6, BLE and WiFi cannot
// fit in memory at the same time, and after touching WiFi the BLE scan fails
// to restart (0x1) in the same session. Each window therefore runs on a cold
// boot: the app saves the next phase here and calls esp_restart(), then
// relaunches automatically on reboot.
#define SURV_MUX_KEY        "surv_mux"
#define SURV_MUX_PHASE_BLE  1
#define SURV_MUX_PHASE_WIFI 2

static bool s_app_running = false;
static surv_event_t s_last_event;
static uint8_t s_last_score = 0;
static bool s_have_event = false;
static bool s_in_help = false;
static uint8_t s_help_page = 0;
static surv_profile_t s_profile = SURV_PROFILE_SURVEIL;
static bool s_active_scan = false;
static TaskHandle_t s_gui_task = NULL;
static gps_t s_latest_gps;
static bool s_have_gps = false;
static portMUX_TYPE s_gps_mux = portMUX_INITIALIZER_UNLOCKED;

static void surv_gps_event_cb(gps_t* gps) {
  if (gps != NULL) {
    portENTER_CRITICAL(&s_gps_mux);
    s_latest_gps = *gps;
    s_have_gps = true;
    portEXIT_CRITICAL(&s_gps_mux);
  }
}

static const char* profile_name(surv_profile_t p) {
  switch (p) {
    case SURV_PROFILE_FLOCK:
      return "FLOCK";
    case SURV_PROFILE_SURVEIL:
      return "ALL";
    case SURV_PROFILE_TRACKERS:
      return "BLE";
    default:
      return "AUTO";
  }
}

static const char* class_to_label(surv_class_t k) {
  switch (k) {
    case SURV_CLASS_FLOCK:
      return "Flock Cam";
    case SURV_CLASS_FLOCK_MFR:
      return "Flock MFR";
    case SURV_CLASS_ALPR:
      return "ALPR Cam";
    case SURV_CLASS_SOUNDTHINKING:
      return "ShotSpotter";
    case SURV_CLASS_AXON:
      return "Axon BodyCam";
    case SURV_CLASS_AIRTAG:
      return "AirTag";
    case SURV_CLASS_SMARTTAG:
      return "SmartTag";
    case SURV_CLASS_IBEACON:
      return "iBeacon";
    case SURV_CLASS_TILE:
      return "Tile";
    case SURV_CLASS_GLASSES:
      return "RayBan Meta";
    case SURV_CLASS_CAM:
      return "IP Camera";
    case SURV_CLASS_ODID:
      return "Drone ODID";
    case SURV_CLASS_SKIMMER:
      return "Skimmer";
    case SURV_CLASS_RAVEN:
      return "Raven Gunshot";
    case SURV_CLASS_PERSIST:
      return "Tracker Suspect";
    default:
      return "Surv Device";
  }
}

static void on_detection(const surv_event_t* ev, uint8_t score) {
  if (ev != NULL) {
    s_last_event = *ev;
    s_have_event = true;
    gps_t gps_snap;
    bool have_gps = false;

    portENTER_CRITICAL(&s_gps_mux);
    if (s_have_gps) {
      gps_snap = s_latest_gps;
      have_gps = true;
    }
    portEXIT_CRITICAL(&s_gps_mux);

    surveillance_log_detection(ev, score, have_gps ? &gps_snap : NULL);
    if (have_gps) {
      surveillance_log_gpx_waypoint(ev, &gps_snap);
    }
  }
  s_last_score = score;
}

static void gui_update_task(void* arg) {
  (void) arg;
  while (s_app_running) {
    if (!s_in_help) {
      uint8_t ch = surv_radio_current_channel();
      surv_event_t ev_snap = {0};
      bool have_ev = s_have_event;
      if (have_ev) {
        ev_snap = s_last_event;
      }
      const char* label = have_ev ? class_to_label(ev_snap.klass) : NULL;
      uint8_t ev_ch =
          (have_ev && ev_snap.proto == SURV_PROTO_WIFI) ? ev_snap.channel : ch;

      bool gps_fix = false;
      portENTER_CRITICAL(&s_gps_mux);
      if (s_have_gps) {
        gps_fix =
            (s_latest_gps.valid || s_latest_gps.sats_in_use > 0) &&
            (s_latest_gps.latitude != 0.0f || s_latest_gps.longitude != 0.0f);
      }
      portEXIT_CRITICAL(&s_gps_mux);

      surv_log_stats_t stats = {0};
      surveillance_log_get_stats(&stats);

      surveillance_screens_show_status(surv_engine_score(),
                                       profile_name(s_profile), label,
                                       have_ev ? &ev_snap : NULL, ev_ch,
                                       gps_fix, &stats, surv_queue_overflows());
    }
    vTaskDelay(pdMS_TO_TICKS(250));
  }
  s_gui_task = NULL;
  vTaskDelete(NULL);
}

static void start_radio_for_profile(void);

static void surveillance_input_cb(uint8_t button_name, uint8_t button_event) {
  if (button_event != BUTTON_PRESS_DOWN) {
    return;
  }
  if (s_in_help) {
    if (button_name == BUTTON_LEFT || button_name == BUTTON_BOOT ||
        button_name == BUTTON_UP) {
      s_in_help = false;
      oled_screen_clear();
    } else if (button_name == BUTTON_DOWN) {
      s_help_page = (s_help_page + 1) % 2;
      surveillance_screens_show_help(s_help_page);
    }
    return;
  }

  switch (button_name) {
    case BUTTON_LEFT:
      /* Leave through the menu: its exit callback (surveillance_module_stop)
         tears down, then the parent menu is redrawn. */
      app_manager_exit();
      break;
    case BUTTON_UP:
      s_in_help = true;
      s_help_page = 0;
      surveillance_screens_show_help(s_help_page);
      break;
    case BUTTON_DOWN:
      // Rotate between Flock (WiFi) and Trackers (BLE)
      s_profile = (s_profile == SURV_PROFILE_FLOCK) ? SURV_PROFILE_TRACKERS
                                                    : SURV_PROFILE_FLOCK;
      surv_stop();
      start_radio_for_profile();
      break;
    case BUTTON_RIGHT:
      // Toggle active scan
      s_active_scan = !s_active_scan;
      surv_stop();
      start_radio_for_profile();
      break;
    case BUTTON_BOOT:
      s_have_event = false;
      break;
    default:
      break;
  }
}

// Start the radio stack for the active profile.
static void start_radio_for_profile(void) {
  preferences_put_uchar(SURV_MUX_KEY, 0);
  surv_begin(s_profile, s_active_scan);
}

void surveillance_module_begin_all(void) {
  s_profile = SURV_PROFILE_TRACKERS;
  surveillance_module_begin();
}

void surveillance_module_begin_flock(void) {
  s_profile = SURV_PROFILE_FLOCK;
  surveillance_module_begin();
}

void surveillance_module_begin_trackers(void) {
  s_profile = SURV_PROFILE_TRACKERS;
  surveillance_module_begin();
}

void surveillance_module_show_help(void) {
  menus_module_set_app_state(true, surveillance_input_cb);
  s_in_help = true;
  s_help_page = 0;
  surveillance_screens_show_help(0);
}

void surveillance_module_begin(void) {
  if (radio_selector_is_stack_initialized()) {
    surveillance_screens_show_radio_busy();
    menus_module_set_app_state(true, surveillance_input_cb);
    return;
  }

  s_app_running = true;
  s_in_help = false;
  s_have_event = false;
  s_last_score = 0;
  if (s_profile > SURV_PROFILE_TRACKERS || s_profile == SURV_PROFILE_SURVEIL) {
    s_profile = SURV_PROFILE_TRACKERS;
  }
  s_active_scan = preferences_get_uchar("surv_active", 0) != 0;

  // Always start GPS reader (supports both internal ATGM and external J2 GPS,
  // matching wardriving_module / warbee_module / warthread_module)
  gps_module_register_cb(surv_gps_event_cb);
  gps_module_start_scan();
  surveillance_log_begin();

  menus_module_set_app_state(true, surveillance_input_cb);
  surv_register_cb(on_detection);
  start_radio_for_profile();

  if (xTaskCreate(gui_update_task, "surv_gui", 4096, NULL, 4, &s_gui_task) !=
      pdPASS) {
    ESP_LOGE(TAG, "Failed to create gui update task");
  }
}

void surveillance_module_stop(void) {
  s_app_running = false;
  ESP_LOGI(TAG, "stop: exit via back");

  // 1. Wait for GUI task to finish to avoid I2C collisions on the OLED screen
  while (s_gui_task != NULL) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  // 2. Stop the surveillance engine and radio
  surv_stop();

  // 3. Clear any persisted state
  preferences_put_uchar(SURV_MUX_KEY, 0);
  surveillance_log_flush();

  gps_module_stop_read();
  gps_module_unregister_cb();
  portENTER_CRITICAL(&s_gps_mux);
  s_have_gps = false;
  portEXIT_CRITICAL(&s_gps_mux);

  // 4. Restore menu and screen state
  menus_module_set_default_input();
  oled_screen_clear();
}

void surveillance_module_boot_resume(void) {
  // Disabled: scanning runs in the same session without chip reboots
  preferences_put_uchar(SURV_MUX_KEY, 0);
}

// ---------------------------------------------------------------------------
// app_manager callbacks
// ---------------------------------------------------------------------------
static void surveillance_on_enter(void) {
  surveillance_module_begin();
}

static void surveillance_on_input(uint8_t button_name, uint8_t button_event) {
  // Reuse the existing input handler
  surveillance_input_cb(button_name, button_event);
}

static void surveillance_on_exit(void) {
  surveillance_module_stop();
}

// Wrapper for menu entry
void app_manager_enter_wrapper_surveillance(void) {
  extern const minino_app_t surveillance_app;
  app_manager_enter(&surveillance_app);
}

// App definition for app_manager
const minino_app_t surveillance_app = {
    .name = "surveillance",
    .on_enter = surveillance_on_enter,
    .on_input = surveillance_on_input,
    .on_exit = surveillance_on_exit,
};

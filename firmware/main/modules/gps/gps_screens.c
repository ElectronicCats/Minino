#include "gps_screens.h"
#include <inttypes.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "sd_card.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "general_radio_selection.h"
#include "general_screens.h"
#include "general_scrolling_text.h"
#include "general_submenu.h"
#include "gps_hw.h"
#include "gps_module.h"
#include "menus_module.h"
#include "oled_screen.h"
#include "preferences.h"

/* Minimum interval between OLED refreshes (microseconds) = 700ms.
 * The NMEA parser fires GPS_UPDATE once all sentences in a cycle are
 * received. At 1 Hz this is once per second, but during satellite
 * acquisition GSV sentences can increase the firing rate to 5–10 Hz,
 * causing rapid clear+redraw cycles that look like flicker on the OLED.
 * Throttling to 700 ms eliminates flicker while keeping updates responsive.
 */
#define GPS_SCREEN_REFRESH_INTERVAL_US (700 * 1000)
static int64_t gps_screen_last_refresh_us = 0;

/* Per-screen display diff caches. Reset on every scan start/stop so re-entering
   a screen always replaces "Waiting Signal" on the first GPS_UPDATE event. */
static int test_last_sats = -1;
static int dt_last_sats = -1;
static uint8_t dt_last_sec = 255;
static uint8_t dt_last_min = 255;
static uint8_t dt_last_hour = 255;
static uint8_t dt_last_day = 255;
static int loc_last_sats = -1;
static float loc_last_lat = -999.0f;
static float loc_last_lon = -999.0f;
static float loc_last_alt = -999.0f;
static int spd_last_sats = -1;
static float spd_last_spd = -999.0f;

void gps_screens_reset_cache(void) {
  gps_screen_last_refresh_us = 0;
  test_last_sats = -1;
  dt_last_sats = -1;
  dt_last_sec = 255;
  dt_last_min = 255;
  dt_last_hour = 255;
  dt_last_day = 255;
  loc_last_sats = -1;
  loc_last_lat = -999.0f;
  loc_last_lon = -999.0f;
  loc_last_alt = -999.0f;
  spd_last_sats = -1;
  spd_last_spd = -999.0f;
}

static SemaphoreHandle_t route_mutex = NULL;
static char* gps_route_file_name = NULL;
static char* gps_route_file_buffer = NULL;
static uint16_t gps_route_lines = 0;
static bool gps_route_recording = false;
static uint16_t gps_route_points_saved = 0;

static const char* TAG = "route";

static const char* config_menu_options[] = {"External GPS", "Baudrate",
                                            "AGNSS",        "Power mode",
                                            "Advanced",     "Update Rate"};
static const char* external_options[] = {"Disable", "Enable"};
static const char* baudrate_options[] = {"9600", "38400", "57600", "115200"};
static const char* agnss_options[] = {"Disable", "Enable"};
static const char* power_options[] = {"Normal", "LOW_POWER", "STANDBY"};
static const char* advanced_options[] = {"Disable", "Enable"};
static const char* update_rate_options[] = {"1 Hz", "5 Hz", "10 Hz"};
static uint16_t last_config_selection = 0;

#define GPS_ROUTE_DIR_NAME          "/GPS_Route"
#define GPS_ROUTE_FILE_SIZE         8192
#define GPS_ROUTE_CSV_HEADER_LINES  1
#define GPS_ROUTE_MAX_CSV_LINES     20  // Reduce to write more frequently
#define GPS_ROUTE_SAVE_INTERVAL_SEC 5
const char* gps_route_gpx_header =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<gpx version=\"1.1\" creator=\"MININO-GPS\">\n"
    "  <metadata>\n"
    "    <name>Minino Trail</name>\n"
    "    <time>%s</time>\n"
    "  </metadata>\n"
    "  <trk>\n"
    "    <name>Minino Track</name>\n"
    "    <trkseg>\n";
const char* gps_route_gpx_footer =
    "    </trkseg>\n"
    "  </trk>\n"
    "</gpx>\n";

char* gps_help[] = {
    "Verify your",    "time zone if", "the time is not",
    "correct, go to", "`Settings/",   "System/Time",
    "zone` and",      "select the",   "correct one.",
};
static const general_menu_t gps_help_menu = {
    .menu_count = 9,
    .menu_items = gps_help,
    .menu_level = GENERAL_TREE_APP_MENU};

typedef enum {
  CONFIG_EXTERNAL,
  CONFIG_BAUDRATE,
  CONFIG_AGNSS,
  CONFIG_POWWER,
  CONFIG_ADVANCED,
  CONFIG_URATE
} config_menu_options_t;

void gps_screens_show_help() {
  general_register_scrolling_menu(&gps_help_menu);
  general_screen_display_scrolling_text_handler(menus_module_exit_app);
}

void gps_screen_running_test(void) {
  oled_screen_clear_buffer();
  oled_screen_display_text_center("Getting", 0, OLED_DISPLAY_NORMAL);
  oled_screen_display_text_center("Info", 1, OLED_DISPLAY_NORMAL);
  oled_screen_display_show();
}

static void gps_screens_test(gps_t* gps) {
  if (gps == NULL)
    return;
  if (test_last_sats == gps->sats_in_use && gps->sats_in_use == 0)
    return;
  test_last_sats = gps->sats_in_use;

  char str[32];
  char str2[32];
  oled_screen_clear_buffer();
  if (gps->sats_in_use == 0) {
    snprintf(str, sizeof(str), "Signal: None    ");
    snprintf(str2, sizeof(str2), "Sats: 0         ");
  } else {
    snprintf(str, sizeof(str), "Signal: %-8s",
             gps_module_get_signal_strength(gps));
    snprintf(str2, sizeof(str2), "Sats: %-10d", gps->sats_in_use);
  }

  oled_screen_display_text_center("UTC Date-Time", 0, OLED_DISPLAY_NORMAL);
  oled_screen_display_text(str, 0, 1, OLED_DISPLAY_NORMAL);
  oled_screen_display_text(str2, 0, 2, OLED_DISPLAY_NORMAL);

  snprintf(str, sizeof(str), "Date: %04d/%02d/%02d", gps->date.year,
           gps->date.month, gps->date.day);
  oled_screen_display_text(str, 0, 3, OLED_DISPLAY_NORMAL);
  snprintf(str, sizeof(str), "Time: %02d:%02d:%02d  ", gps->tim.hour,
           gps->tim.minute, gps->tim.second);
  oled_screen_display_text(str, 0, 4, OLED_DISPLAY_NORMAL);
  oled_screen_display_show();
}

static void gps_screens_update_date_and_time(gps_t* gps) {
  if (gps == NULL || gps->sats_in_use == 0) {
    if (dt_last_sats == 0) {
      /* Already showing searching screen, avoid redraw flicker */
      return;
    }
    dt_last_sats = 0;
    dt_last_sec = 255;
    oled_screen_clear_buffer();
    oled_screen_display_text_center("UTC Date-Time", 0, OLED_DISPLAY_NORMAL);
    oled_screen_display_text_center("Searching...", 3, OLED_DISPLAY_NORMAL);
    oled_screen_display_show();
    return;
  }

  /* Only redraw if second, time, date or satellites changed */
  if (dt_last_sats == gps->sats_in_use && dt_last_sec == gps->tim.second &&
      dt_last_min == gps->tim.minute && dt_last_hour == gps->tim.hour &&
      dt_last_day == gps->date.day) {
    return;
  }

  bool first_fix = (dt_last_sats == 0 || dt_last_sats == -1);
  dt_last_sats = gps->sats_in_use;
  dt_last_sec = gps->tim.second;
  dt_last_min = gps->tim.minute;
  dt_last_hour = gps->tim.hour;
  dt_last_day = gps->date.day;

  if (first_fix) {
    oled_screen_clear();
  }

  char line[32];
  oled_screen_display_text_center("UTC Date-Time", 0, OLED_DISPLAY_NORMAL);

  snprintf(line, sizeof(line), "Signal: %-8s",
           gps_module_get_signal_strength(gps));
  oled_screen_display_text(line, 0, 1, OLED_DISPLAY_NORMAL);

  snprintf(line, sizeof(line), "Date: %04d/%02d/%02d", gps->date.year,
           gps->date.month, gps->date.day);
  oled_screen_display_text(line, 0, 3, OLED_DISPLAY_NORMAL);

  snprintf(line, sizeof(line), "Time: %02d:%02d:%02d  ", gps->tim.hour,
           gps->tim.minute, gps->tim.second);
  oled_screen_display_text(line, 0, 4, OLED_DISPLAY_NORMAL);
}

static void gps_screens_update_location(gps_t* gps) {
  if (gps == NULL || gps->sats_in_use == 0) {
    if (loc_last_sats == 0) {
      return;
    }
    loc_last_sats = 0;
    oled_screen_clear_buffer();
    oled_screen_display_text_center("Location", 0, OLED_DISPLAY_NORMAL);
    oled_screen_display_text_center("Searching...", 3, OLED_DISPLAY_NORMAL);
    oled_screen_display_show();
    return;
  }

  if (loc_last_sats == gps->sats_in_use &&
      fabsf(loc_last_lat - gps->latitude) < 0.00001f &&
      fabsf(loc_last_lon - gps->longitude) < 0.00001f &&
      fabsf(loc_last_alt - gps->altitude) < 0.1f) {
    return;
  }

  bool first_fix = (loc_last_sats == 0 || loc_last_sats == -1);
  loc_last_sats = gps->sats_in_use;
  loc_last_lat = gps->latitude;
  loc_last_lon = gps->longitude;
  loc_last_alt = gps->altitude;

  if (first_fix) {
    oled_screen_clear();
  }

  char line[32];
  snprintf(line, sizeof(line), "Signal: %-8s",
           gps_module_get_signal_strength(gps));
  oled_screen_display_text(line, 0, 0, OLED_DISPLAY_NORMAL);
  oled_screen_display_text("Latitude:       ", 0, 2, OLED_DISPLAY_NORMAL);
  snprintf(line, sizeof(line), "  %.05f N     ", gps->latitude);
  oled_screen_display_text(line, 0, 3, OLED_DISPLAY_NORMAL);
  oled_screen_display_text("Longitude:      ", 0, 4, OLED_DISPLAY_NORMAL);
  snprintf(line, sizeof(line), "  %.05f E     ", gps->longitude);
  oled_screen_display_text(line, 0, 5, OLED_DISPLAY_NORMAL);
  oled_screen_display_text("Altitude:       ", 0, 6, OLED_DISPLAY_NORMAL);
  snprintf(line, sizeof(line), "  %.02fm       ", gps->altitude);
  oled_screen_display_text(line, 0, 7, OLED_DISPLAY_NORMAL);
}

static void gps_screens_save_location(gps_t* gps) {
  if (route_mutex == NULL) {
    route_mutex = xSemaphoreCreateMutex();
  }
  if (xSemaphoreTake(route_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return;
  }
  if (!menus_module_get_app_state()) {
    xSemaphoreGive(route_mutex);
    return;
  }
  static uint32_t counter = 0;
  counter++;

  if (gps == NULL || gps->sats_in_use == 0) {
    oled_screen_clear();
    oled_screen_display_text_center("No GPS Signal", 3, OLED_DISPLAY_NORMAL);
    oled_screen_display_show();
    xSemaphoreGive(route_mutex);
    return;
  }

  if (!gps_route_recording) {
    gps_route_recording = true;
    gps_route_lines = GPS_ROUTE_CSV_HEADER_LINES;
    gps_route_points_saved = 0;

    esp_err_t err = sd_card_mount();
    if (err != ESP_OK) {
      oled_screen_clear();
      oled_screen_display_text_center("No SD Card", 2, OLED_DISPLAY_NORMAL);
      oled_screen_display_text_center("detected!", 3, OLED_DISPLAY_NORMAL);
      oled_screen_display_show();
      gps_route_recording = false;
      xSemaphoreGive(route_mutex);
      return;
    }

    err = sd_card_create_dir(GPS_ROUTE_DIR_NAME);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to create %s directory: %s", GPS_ROUTE_DIR_NAME,
               esp_err_to_name(err));
      sd_card_unmount();
      gps_route_recording = false;
      xSemaphoreGive(route_mutex);
      return;
    }

    gps_route_file_name = malloc(strlen(GPS_ROUTE_DIR_NAME) + 48);
    if (gps_route_file_name == NULL) {
      ESP_LOGE(TAG, "Failed to allocate memory for gps_route_file_name");
      sd_card_unmount();
      gps_route_recording = false;
      xSemaphoreGive(route_mutex);
      return;
    }

    gps_route_file_buffer = malloc(GPS_ROUTE_FILE_SIZE);
    if (gps_route_file_buffer == NULL) {
      ESP_LOGE(TAG, "Failed to allocate memory for gps_route_file_buffer");
      free(gps_route_file_name);
      gps_route_file_name = NULL;
      sd_card_unmount();
      gps_route_recording = false;
      xSemaphoreGive(route_mutex);
      return;
    }

    char* full_date_time = get_full_date_time(gps);
    if (full_date_time == NULL) {
      ESP_LOGE(TAG, "Failed to get full date time");
      free(gps_route_file_name);
      gps_route_file_name = NULL;
      free(gps_route_file_buffer);
      gps_route_file_buffer = NULL;
      sd_card_unmount();
      gps_route_recording = false;
      xSemaphoreGive(route_mutex);
      return;
    }

    snprintf(gps_route_file_name, strlen(GPS_ROUTE_DIR_NAME) + 48,
             "%s/Route_%s.gpx", GPS_ROUTE_DIR_NAME, full_date_time);
    free(full_date_time);
    for (size_t i = 0; i < strlen(gps_route_file_name); i++) {
      if (gps_route_file_name[i] == ' ')
        gps_route_file_name[i] = '_';
      if (gps_route_file_name[i] == ':')
        gps_route_file_name[i] = '-';
    }

    char iso_time[32];
    snprintf(iso_time, sizeof(iso_time), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             gps->date.year, gps->date.month, gps->date.day, gps->tim.hour,
             gps->tim.minute, gps->tim.second);

    snprintf(gps_route_file_buffer, GPS_ROUTE_FILE_SIZE, gps_route_gpx_header,
             iso_time);
    esp_err_t err_header =
        sd_card_append_to_file(gps_route_file_name, gps_route_file_buffer);
    if (err_header != ESP_OK) {
      ESP_LOGE(TAG, "Failed to write GPX header: %s",
               esp_err_to_name(err_header));
      free(gps_route_file_name);
      gps_route_file_name = NULL;
      free(gps_route_file_buffer);
      gps_route_file_buffer = NULL;
      sd_card_unmount();
      gps_route_recording = false;
      xSemaphoreGive(route_mutex);
      return;
    }
    gps_route_file_buffer[0] = '\0';  // Clear buffer after writing the header
  }

  char str[32];
  oled_screen_clear_buffer();
  snprintf(str, sizeof(str), "Points: %u", gps_route_points_saved);
  oled_screen_display_text(str, 0, 0, OLED_DISPLAY_NORMAL);
  snprintf(str, sizeof(str), "Lat: %.05f", gps->latitude);
  oled_screen_display_text(str, 0, 2, OLED_DISPLAY_NORMAL);
  snprintf(str, sizeof(str), "Lon: %.05f", gps->longitude);
  oled_screen_display_text(str, 0, 3, OLED_DISPLAY_NORMAL);
  oled_screen_display_show();

  if (counter % GPS_ROUTE_SAVE_INTERVAL_SEC == 0) {
    if (gps->sats_in_use == 0) {
      oled_screen_clear();
      oled_screen_display_text_center("No GPS Signal", 3, OLED_DISPLAY_NORMAL);
      oled_screen_display_show();
      xSemaphoreGive(route_mutex);
      return;
    }

    char* gpx_line_buffer = malloc(256);
    if (gpx_line_buffer == NULL) {
      ESP_LOGE(TAG, "Failed to allocate memory for gpx_line_buffer");
      xSemaphoreGive(route_mutex);
      return;
    }

    char iso_time[32];
    snprintf(iso_time, sizeof(iso_time), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             gps->date.year, gps->date.month, gps->date.day, gps->tim.hour,
             gps->tim.minute, gps->tim.second);

    snprintf(gpx_line_buffer, 256,
             "      <trkpt lat=\"%.05f\" lon=\"%.05f\">\n"
             "        <ele>%.02f</ele>\n"
             "        <time>%s</time>\n"
             "      </trkpt>\n",
             gps->latitude, gps->longitude, gps->altitude, iso_time);

    if (strlen(gps_route_file_buffer) + strlen(gpx_line_buffer) <
        GPS_ROUTE_FILE_SIZE) {
      strcat(gps_route_file_buffer, gpx_line_buffer);
      gps_route_lines++;
      gps_route_points_saved++;
    } else {
      ESP_LOGW(TAG, "Buffer full, appending to SD");
      esp_err_t err =
          sd_card_append_to_file(gps_route_file_name, gps_route_file_buffer);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to append to SD: %s", esp_err_to_name(err));
      }
      gps_route_file_buffer[0] = '\0';  // Clear buffer
      gps_route_lines = GPS_ROUTE_CSV_HEADER_LINES;
    }
    free(gpx_line_buffer);
  }
  xSemaphoreGive(route_mutex);
}

void gps_screens_stop_route_recording() {
  if (route_mutex == NULL) {
    route_mutex = xSemaphoreCreateMutex();
  }
  if (xSemaphoreTake(route_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    ESP_LOGE(TAG, "Failed to obtain route_mutex on stop");
    return;
  }
  if (gps_route_recording) {
    // Write any pending points in the buffer
    if (gps_route_file_buffer != NULL && gps_route_file_buffer[0] != '\0') {
      esp_err_t err =
          sd_card_append_to_file(gps_route_file_name, gps_route_file_buffer);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to append final points: %s",
                 esp_err_to_name(err));
      }
    }
    // Write the GPX footer
    if (gps_route_file_name != NULL) {
      esp_err_t err = sd_card_append_to_file(gps_route_file_name,
                                             (char*) gps_route_gpx_footer);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to append GPX footer: %s", esp_err_to_name(err));
      }
    }
    if (gps_route_file_buffer) {
      free(gps_route_file_buffer);
      gps_route_file_buffer = NULL;
    }
    if (gps_route_file_name) {
      free(gps_route_file_name);
      gps_route_file_name = NULL;
    }
    sd_card_unmount();
    gps_route_recording = false;
    gps_route_points_saved = 0;
    gps_route_lines = 0;
    ESP_LOGI(TAG, "Route recording stopped, SD card unmounted");
  }
  xSemaphoreGive(route_mutex);
  gps_module_stop_read();
}

static void gps_screens_update_speed(gps_t* gps) {
  if (gps == NULL || gps->sats_in_use == 0) {
    if (spd_last_sats == 0)
      return;
    spd_last_sats = 0;
    oled_screen_clear_buffer();
    oled_screen_display_text_center("Speed", 0, OLED_DISPLAY_NORMAL);
    oled_screen_display_text_center("Searching...", 3, OLED_DISPLAY_NORMAL);
    oled_screen_display_show();
    return;
  }

  if (spd_last_sats == gps->sats_in_use &&
      fabsf(spd_last_spd - gps->speed) < 0.05f) {
    return;
  }

  bool first_fix = (spd_last_sats == 0 || spd_last_sats == -1);
  spd_last_sats = gps->sats_in_use;
  spd_last_spd = gps->speed;

  if (first_fix) {
    oled_screen_clear();
  }

  char line[32];
  oled_screen_display_text_center("Speed", 0, OLED_DISPLAY_NORMAL);
  snprintf(line, sizeof(line), "Signal: %-8s",
           gps_module_get_signal_strength(gps));
  oled_screen_display_text(line, 0, 1, OLED_DISPLAY_NORMAL);
  snprintf(line, sizeof(line), "Speed: %.02fm/s   ", gps->speed);
  oled_screen_display_text(line, 0, 3, OLED_DISPLAY_NORMAL);
}

void gps_screens_show_waiting_signal() {
  char source_line[24];
  oled_screen_clear_buffer();
  oled_screen_display_text_center("Waiting Signal", 0, OLED_DISPLAY_NORMAL);
  if (gps_hw_is_external()) {
    snprintf(source_line, sizeof(source_line), "Ext J2 %" PRIu32,
             gps_hw_get_baudrate());
    oled_screen_display_text_center(source_line, 3, OLED_DISPLAY_NORMAL);
  } else {
    oled_screen_display_text_center("Internal GPS", 3, OLED_DISPLAY_NORMAL);
  }
  oled_screen_display_show();
}

void gps_screens_show_external_disconnected(void) {
  if (!menus_module_get_app_state()) {
    return;
  }
  switch (menus_module_get_current_menu()) {
    case MENU_GPS_DATE_TIME:
    case MENU_GPS_LOCATION:
    case MENU_GPS_SPEED:
    case MENU_GPS_ROUTE:
    case MENU_GPS_TEST:
      break;
    default:
      return;
  }
  char baud_line[24];
  snprintf(baud_line, sizeof(baud_line), "Baud: %" PRIu32,
           gps_hw_get_baudrate());
  oled_screen_clear_buffer();
  oled_screen_display_text_center("External GPS", 0, OLED_DISPLAY_NORMAL);
  oled_screen_display_text_center("Disconnected", 2, OLED_DISPLAY_INVERT);
  oled_screen_display_text_center("Check J2 wiring", 4, OLED_DISPLAY_NORMAL);
  oled_screen_display_text_center(baud_line, 5, OLED_DISPLAY_NORMAL);
  oled_screen_display_show();
}

static void external_radio_handler(uint8_t option) {
  gps_hw_set_external(option == 1);
  gps_module_restart_scan();
}

static void gps_screens_show_external(void) {
  general_radio_selection_menu_t settings = {0};
  settings.banner = "External GPS";
  settings.options = external_options;
  settings.options_count = sizeof(external_options) / sizeof(char*);
  settings.select_cb = external_radio_handler;
  settings.style = RADIO_SELECTION_OLD_STYLE;
  settings.exit_cb = gps_screens_show_config;
  settings.current_option = gps_hw_is_external() ? 1 : 0;
  general_radio_selection(settings);
}

static void baudrate_radio_handler(uint8_t option) {
  gps_hw_set_baud_index(option);
  if (gps_hw_is_external()) {
    gps_module_restart_scan();
  }
}

static void gps_screens_show_baudrate(void) {
  general_radio_selection_menu_t settings = {0};
  settings.banner = "Baudrate";
  settings.options = baudrate_options;
  settings.options_count = sizeof(baudrate_options) / sizeof(char*);
  settings.select_cb = baudrate_radio_handler;
  settings.style = RADIO_SELECTION_OLD_STYLE;
  settings.exit_cb = gps_screens_show_config;
  settings.current_option = gps_hw_get_baud_index();
  general_radio_selection(settings);
}

static void agnss_radio_handler(uint8_t option) {
  preferences_put_int(AGNSS_OPTIONS_PREF_KEY, option);
  gps_module_reconfigure_options(GPS_INIT_AGNSS_ONLY);
}

static void gps_screens_show_agnss(void) {
  general_radio_selection_menu_t settings = {0};
  settings.banner = "En/Disable AGNSS";
  settings.options = agnss_options;
  settings.options_count = sizeof(agnss_options) / sizeof(char*);
  settings.select_cb = agnss_radio_handler;
  settings.style = RADIO_SELECTION_OLD_STYLE;
  settings.exit_cb = gps_screens_show_config;
  settings.current_option = preferences_get_int(AGNSS_OPTIONS_PREF_KEY, 1);
  general_radio_selection(settings);
}

static void power_radio_handler(uint8_t option) {
  preferences_put_int(POWER_OPTIONS_PREF_KEY, option);
  gps_module_reconfigure_options(GPS_INIT_POWER_ONLY);
}

static void gps_screens_show_power(void) {
  general_radio_selection_menu_t settings = {0};
  settings.banner = "Power Mode";
  settings.options = power_options;
  settings.options_count = sizeof(power_options) / sizeof(char*);
  settings.select_cb = power_radio_handler;
  settings.style = RADIO_SELECTION_OLD_STYLE;
  settings.exit_cb = gps_screens_show_config;
  settings.current_option = preferences_get_int(POWER_OPTIONS_PREF_KEY, 0);
  general_radio_selection(settings);
}

static void advanced_radio_handler(uint8_t option) {
  preferences_put_int(ADVANCED_OPTIONS_PREF_KEY, option);
  // Reset advanced config flag so it can be reapplied
  gps_hw_reset_advanced_config();
  gps_module_reconfigure_options(GPS_INIT_ADVANCED_ONLY);
}

static void gps_screens_show_advanced(void) {
  general_radio_selection_menu_t settings = {0};
  settings.banner = "Advanced Mode";
  settings.options = advanced_options;
  settings.options_count = sizeof(advanced_options) / sizeof(char*);
  settings.select_cb = advanced_radio_handler;
  settings.style = RADIO_SELECTION_OLD_STYLE;
  settings.exit_cb = gps_screens_show_config;
  settings.current_option = preferences_get_int(ADVANCED_OPTIONS_PREF_KEY, 1);
  general_radio_selection(settings);
}

static void update_rate_radio_handler(uint8_t option) {
  preferences_put_int(URATE_OPTIONS_PREF_KEY, option);
  gps_module_reconfigure_options(GPS_INIT_UPDATERATE_ONLY);
}

static void gps_screens_show_urate(void) {
  general_radio_selection_menu_t settings = {0};
  settings.banner = "Update Rate";
  settings.options = update_rate_options;
  settings.options_count = sizeof(update_rate_options) / sizeof(char*);
  settings.select_cb = update_rate_radio_handler;
  settings.style = RADIO_SELECTION_OLD_STYLE;
  settings.exit_cb = gps_screens_show_config;
  settings.current_option = preferences_get_int(URATE_OPTIONS_PREF_KEY, 1);
  general_radio_selection(settings);
}

static void config_main_handler(uint8_t option) {
  last_config_selection = option;
  switch (option) {
    case CONFIG_EXTERNAL:
      gps_screens_show_external();
      break;
    case CONFIG_BAUDRATE:
      gps_screens_show_baudrate();
      break;
    case CONFIG_AGNSS:
      gps_screens_show_agnss();
      break;
    case CONFIG_POWWER:
      gps_screens_show_power();
      break;
    case CONFIG_ADVANCED:
      gps_screens_show_advanced();
      break;
    case CONFIG_URATE:
      gps_screens_show_urate();
      break;
    default:
      break;
  }
}

void gps_screens_show_config(void) {
  general_submenu_menu_t main = {0};
  uint8_t count = gps_hw_is_external()
                      ? 2
                      : (uint8_t) (sizeof(config_menu_options) / sizeof(char*));
  if (last_config_selection >= count) {
    last_config_selection = 0;
  }
  main.options = config_menu_options;
  main.options_count = count;
  main.select_cb = config_main_handler;
  main.selected_option = last_config_selection;
  main.exit_cb = menus_module_exit_app;
  general_submenu(main);
}

void gps_screens_update_handler(gps_t* gps) {
  // Check if we're still in a GPS screen before updating
  if (!menus_module_get_app_state()) {
    return;
  }

  menu_idx_t current = menus_module_get_current_menu();

  // Rate-limit OLED refreshes to avoid flicker during GPS signal acquisition.
  // During acquisition, GSV sentences cause the NMEA cycle to fire at up to
  // 5-10 Hz. Each screen function calls oled_screen_clear_buffer() which wipes
  // the display before the I2C transfer completes, causing visible flicker.
  // Exception: MENU_GPS_ROUTE (GPX track logging) is not rate-limited because
  // it does not clear/redraw the display on every call.
  if (current != MENU_GPS_ROUTE) {
    int64_t now_us = esp_timer_get_time();
    if ((now_us - gps_screen_last_refresh_us) <
        GPS_SCREEN_REFRESH_INTERVAL_US) {
      return;
    }
    gps_screen_last_refresh_us = now_us;
  }

  switch (current) {
    case MENU_GPS_DATE_TIME:
      gps_screens_update_date_and_time(gps);
      break;
    case MENU_GPS_LOCATION:
      gps_screens_update_location(gps);
      break;
    case MENU_GPS_SPEED:
      gps_screens_update_speed(gps);
      break;
    case MENU_GPS_ROUTE:
      gps_screens_save_location(gps);
      break;
    case MENU_GPS_TEST:
      gps_screens_test(gps);
      break;
    default:
      return;
  }
}
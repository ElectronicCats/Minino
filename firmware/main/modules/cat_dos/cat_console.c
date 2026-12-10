/* Console example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include "cat_console.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "argtable3/argtable3.h"
#include "cmd_catdos.h"
#include "cmd_control.h"
#include "cmd_wifi.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "linenoise/linenoise.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "oled_screen.h"
#include "preferences.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#include "cmd_wifi_list.h"
#include "drone_id_cmd.h"
#include "modbus_client_cmd.h"
#include "modbus_dos_cmd.h"
#include "modbus_engine.h"
#include "modbus_engine_cmd.h"

#include "captive_cmd.h"
#include "esp_sdr_memory.h"
#include "esp_sdr_module.h"
#include "gattcmd_cmd.h"
#include "hello_cmd.h"

static const char* TAG = "cat_console";
#define PROMPT_STR "minino"

static ctrl_c_callback_t ctrl_c_callback = NULL;
static bool console_paused = false;
static TaskHandle_t s_console_task_handle = NULL;

void cat_console_register_ctrl_c_handler(ctrl_c_callback_t callback) {
  ctrl_c_callback = callback;
}

void unregister_ctrl_c_handler() {
  ctrl_c_callback = NULL;
}

__attribute__((unused)) static void initialize_nvs(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}

static void initialize_console(void) {
  /* Drain stdout before reconfiguring it */
  fflush(stdout);
  fsync(fileno(stdout));

  /* Disable buffering on stdin */
  setvbuf(stdin, NULL, _IONBF, 0);

  /*--- Initialize Console ---*/
  esp_console_repl_t* repl = NULL;
  esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
  // initialize_filesystem();
  // repl_config.history_save_path = HISTORY_FILE_PATH;
  repl_config.prompt = "minino>";

  esp_console_dev_usb_serial_jtag_config_t usbjtag_config =
      ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usbjtag_config,
                                                       &repl_config, &repl));
}

void show_dos_commands() {
  register_catdos_commands();
}

static void cat_console_default() {
  /* Prompt to be printed before each line.
   * This can be customized, made dynamic, etc.
   */
  const char* prompt = LOG_COLOR_I PROMPT_STR "> " LOG_RESET_COLOR;

  printf(
      "\n"
      "Welcome to the Minino Console.\n"
      "Type 'help' to get the list of commands.\n"
      "Use UP/DOWN arrows to navigate through command history.\n"
      "Press TAB when typing command name to auto-complete.\n"
      "Press Enter or Ctrl+C will terminate the current\n"
      "command.\n");

  /* Always use line editing (arrows, DEL, history), like a Linux shell.
   * The terminal probe runs at boot, before any host terminal is open on the
   * USB port, so it always fails and would leave the console in dumb mode
   * forever. esp_console_new_repl_usb_serial_jtag() also probes, so undo it.
   * ponytail: terminals without VT100 support (e.g. Arduino Serial Monitor)
   * will show raw escape codes; add a "dumb" toggle command if that matters. */
  linenoiseSetDumbMode(0);

restart:
  /* Main loop */
  while (true) {
    /* Check if console is paused */
    if (console_paused) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    /* Get a line using linenoise.
     * The line is returned when ENTER is pressed.
     */
    char* line = linenoise(prompt);
    if (line == NULL) { /* Break on EOF or error */
      break;
    }
    /* Add the command to the history if not empty*/
    if (strlen(line) > 0) {
      linenoiseHistoryAdd(line);
#if CONFIG_STORE_HISTORY
      /* Save command history to filesystem */
      linenoiseHistorySave(HISTORY_PATH);
#endif
    }

#if defined(CONFIG_SDR_ENABLE)
    /* If the user is inside the SDR app (even in RX_CAP mode, not yet in
       WEB_HOST) and the ESPARGOS WebSDR viewer or check_spectrum.py sends
       SYNC or RELEASE, automatically switch into SDR Web Host mode. The
       line itself is handed over, so the viewer's first SYNC is answered
       before it gives up and resets the board. */
    if (esp_sdr_module_is_running() &&
        (!strncmp(line, "SYNC ", 5) || !strcmp(line, "RELEASE"))) {
      esp_sdr_module_enter_web_host(line); /* returns when the session ends */
      linenoiseFree(line);
      continue;
    }

    /* The viewer connected outside the SDR app: in a normal boot the
       capture bank is heap, so reboot into SDR mode, which opens the app.
       The USB port drops with the reboot and the viewer has to reconnect. */
    if (!strncmp(line, "SYNC ", 5) && !sdr_bank_is_reserved()) {
      linenoiseFree(line);
      sdr_bank_reboot_into_sdr(); /* does not return when SDR is built in */
      continue;
    }
#endif

    /* Try to run the command */
    int ret;
    esp_err_t err = esp_console_run(line, &ret);
    if (err == ESP_ERR_NOT_FOUND) {
      printf("Command not found\n");
    } else if (err == ESP_ERR_INVALID_ARG) {
      // command was empty
    } else if (err == ESP_OK && ret != ESP_OK) {
      printf("Command returned non-zero  err code: 0x%x (%s)\n", ret,
             esp_err_to_name(ret));
    } else if (err != ESP_OK) {
      printf("Kitty confused: %s\n", esp_err_to_name(err));
    }
    /* linenoise allocates line buffer on the heap, so need to free it */
    linenoiseFree(line);
  }
  if (ctrl_c_callback) {
    ctrl_c_callback();
    unregister_ctrl_c_handler();
  }
  vTaskDelay(pdMS_TO_TICKS(500));
  goto restart;

  ESP_LOGE(TAG, "Finished console");
  esp_console_deinit();
}

static void register_commands() {
  /* Register commands */
  esp_console_register_help_command();
  register_wifi();
  cmd_spamssid_register_commands();
  cmd_control_register_launch_cmd();
  cmd_control_register_press_cmd();
  cmd_control_register_display_cmd();
#if defined(CONFIG_SDR_ENABLE)
  cmd_control_register_sdr_cmd();
#endif
#if defined(CONFIG_RF_SPECTRUM_APP_ENABLE)
  cmd_control_register_threshold_cmd();
#endif
  cmd_control_register_uart_bridge_commands();
  cmd_control_register_system_commands();
#if defined(CONFIG_DRONE_ID_APPS_ENABLE)
  drone_id_cmd_register_location_cmd();
#endif
#if defined(CONFIG_MODBUS_TCP_APP_ENABLE)
  modbus_dos_cmd_register_cmds();
  modbus_client_cmd_register_cmds();
  modbus_engine_cmd_register_cmds();
#endif
#if defined(CONFIG_GATTCMD_APP_ENABLE)
  gattccmd_register_cmd();
#endif
  cmd_wifi_list_register_commands();
  captivecmd_register_cmd();
  // Uncomment to use the demo app commands
  // hello_cmd_register();
}

static void cat_console_task(void* pvParameters) {
  initialize_console();
  register_commands();
  cat_console_default();
  vTaskDelete(NULL);
}

void cat_console_begin() {
#if !defined(CONFIG_CAT_CONSOLE_DEBUG)
  esp_log_level_set(TAG, ESP_LOG_NONE);
#endif
  xTaskCreate(cat_console_task, "cat_console", 6144, NULL, 5,
              &s_console_task_handle);
}

void cat_console_pause(void) {
  if (!console_paused) {
    console_paused = true;
    ESP_LOGI(TAG, "Console paused");
    if (s_console_task_handle != NULL &&
        xTaskGetCurrentTaskHandle() != s_console_task_handle) {
      vTaskSuspend(s_console_task_handle);
    }
  }
}

void cat_console_resume(void) {
  if (console_paused) {
    console_paused = false;
    ESP_LOGI(TAG, "Console resumed");
    if (s_console_task_handle != NULL &&
        xTaskGetCurrentTaskHandle() != s_console_task_handle) {
      vTaskResume(s_console_task_handle);
    }
  }
}

bool cat_console_is_paused(void) {
  return console_paused;
}

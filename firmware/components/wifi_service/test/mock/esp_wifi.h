/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

/* Host stand-in for the parts of esp_wifi.h, esp_err.h and esp_netif.h that
   wifi_service uses. The driver calls are recorded by the test. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
#define ESP_OK                0
#define ESP_FAIL              -1
#define ESP_ERR_INVALID_ARG   0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_WIFI_NOT_INIT 0x3001
const char* esp_err_to_name(esp_err_t err);

typedef enum {
  WIFI_MODE_NULL = 0,
  WIFI_MODE_STA,
  WIFI_MODE_AP,
  WIFI_MODE_APSTA,
  WIFI_MODE_NAN,
  WIFI_MODE_MAX
} wifi_mode_t;
typedef enum { WIFI_IF_STA = 0, WIFI_IF_AP } wifi_interface_t;
typedef enum {
  WIFI_SECOND_CHAN_NONE = 0,
  WIFI_SECOND_CHAN_ABOVE,
  WIFI_SECOND_CHAN_BELOW
} wifi_second_chan_t;

typedef struct {
  int static_rx_buf_num;
  int dynamic_rx_buf_num;
  int dynamic_tx_buf_num;
  int nvs_enable;
} wifi_init_config_t;

/* The values sdkconfig gives the real macro on this board. */
#define MOCK_STATIC_RX  10
#define MOCK_DYNAMIC_RX 32
#define MOCK_DYNAMIC_TX 32
#define WIFI_INIT_CONFIG_DEFAULT()           \
  {                                          \
      .static_rx_buf_num = MOCK_STATIC_RX,   \
      .dynamic_rx_buf_num = MOCK_DYNAMIC_RX, \
      .dynamic_tx_buf_num = MOCK_DYNAMIC_TX, \
      .nvs_enable = 1,                       \
  }

esp_err_t esp_wifi_init(const wifi_init_config_t* config);
esp_err_t esp_wifi_deinit(void);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_get_mode(wifi_mode_t* mode);

typedef struct esp_netif_obj esp_netif_t;
esp_err_t esp_netif_init(void);
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* if_key);
esp_netif_t* esp_netif_create_default_wifi_sta(void);
esp_netif_t* esp_netif_create_default_wifi_ap(void);
esp_err_t esp_event_loop_create_default(void);

#define ESP_LOGE(tag, ...) ((void) (tag))
#define ESP_LOGW(tag, ...) ((void) (tag))
#define ESP_LOGI(tag, ...) ((void) (tag))

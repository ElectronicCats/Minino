// SPDX-License-Identifier: GPL-3.0-or-later
#include "surveillance_screens.h"
#include <stdio.h>
#include <string.h>
#include "oled_screen.h"
#include "surv_engine.h"

static uint8_t s_anim_idx = 0;
static const char SPINNER[] = {'|', '/', '-', '\\'};

static const char* auth_short(const surv_event_t* ev) {
  if (ev == NULL) {
    return "";
  }
  if (ev->proto == SURV_PROTO_BLE) {
    return "BLE";
  }
  switch (ev->authmode) {
    case SURV_AUTH_OPEN:
      return "OPEN";
    case SURV_AUTH_WEP:
      return "WEP";
    case SURV_AUTH_WPA_PSK:
      return "WPA";
    case SURV_AUTH_WPA2_PSK:
      return "WPA2";
    case SURV_AUTH_WPA_WPA2_PSK:
      return "W1/2";
    case SURV_AUTH_WPA3_PSK:
      return "WPA3";
    default:
      return (ev->tier == SURV_TIER_IE_SIG || ev->tier == SURV_TIER_PROBE)
                 ? "PRB"
                 : "WIFI";
  }
}

void surveillance_screens_show_status(uint8_t score,
                                      const char* profile,
                                      const char* last_label,
                                      const surv_event_t* last_ev,
                                      uint8_t channel,
                                      bool gps_fix,
                                      const surv_log_stats_t* log_stats,
                                      uint32_t overflows) {
  char buf[32];
  oled_screen_clear_buffer();

  uint8_t pages = oled_screen_get_pages();
  char spin = SPINNER[(s_anim_idx++) % 4];
  const char* prof = profile ? profile : "ALL";
  bool has_ev =
      (last_ev != NULL && last_label != NULL && last_label[0] != '\0');
  const char* pkt_name =
      (has_ev && last_ev->ssid[0] != '\0') ? last_ev->ssid : last_label;
  const char* sd_tag = "NO";
  uint32_t saved_cnt = 0;
  const char* file_name = "";
  if (log_stats != NULL) {
    saved_cnt = log_stats->saved_count;
    file_name = log_stats->file_name;
    if (log_stats->sd_ready) {
      sd_tag = log_stats->last_write_ok ? "OK" : "ER";
    }
  }

  const char* lvl_badge = "CLEAR";
  bool alert_invert = false;
  if (score >= SURV_SCORE_ALERT) {
    lvl_badge = "!ALERT!";
    alert_invert = true;
  } else if (score >= SURV_SCORE_CAUTION) {
    lvl_badge = "CAUTION";
  }

  if (pages >= 8) {
    // --- Layout 128x64 (8 pages, 16 chars/line) ---
    // Page 0: Header in inverse video
    snprintf(buf, sizeof(buf), "SURV [%-5.5s]  %c", prof, spin);
    oled_screen_display_text(buf, 0, 0, true);

    // Page 1: Threat level and score
    snprintf(buf, sizeof(buf), "[%-7.7s] %3dpts", lvl_badge, score);
    oled_screen_display_text(buf, 0, 1, alert_invert);

    // Page 2: Stored packet SSID/Name + Tier
    if (has_ev) {
      snprintf(buf, sizeof(buf), "%-12.12s T%u", pkt_name,
               (unsigned) last_ev->tier);
    } else {
      snprintf(buf, sizeof(buf), "Tgt:(Searching)");
    }
    oled_screen_display_text(buf, 0, 2, false);

    // Page 3: Stored packet MAC address (12 hex chars)
    if (has_ev) {
      snprintf(buf, sizeof(buf), "MAC:%02X%02X%02X%02X%02X%02X",
               last_ev->mac[0], last_ev->mac[1], last_ev->mac[2],
               last_ev->mac[3], last_ev->mac[4], last_ev->mac[5]);
    } else {
      snprintf(buf, sizeof(buf), "Trs:No threats");
    }
    oled_screen_display_text(buf, 0, 3, false);

    // Page 4: RSSI + Channel/BLE + AuthMode
    if (has_ev) {
      if (last_ev->proto == SURV_PROTO_WIFI) {
        snprintf(buf, sizeof(buf), "%4ddBm C%-2u %-4.4s", last_ev->rssi,
                 (unsigned) channel, auth_short(last_ev));
      } else {
        snprintf(buf, sizeof(buf), "%4ddBm BLE %-4.4s", last_ev->rssi,
                 auth_short(last_ev));
      }
    } else {
      if (channel > 0) {
        snprintf(buf, sizeof(buf), "Rad: WiFi Ch%-2u", (unsigned) channel);
      } else {
        snprintf(buf, sizeof(buf), "Rad: BLE 2.4GHz");
      }
    }
    oled_screen_display_text(buf, 0, 4, false);

    // Page 5: Active session CSV filename or SD status
    if (file_name[0] != '\0') {
      snprintf(buf, sizeof(buf), "%-16.16s", file_name);
    } else if (log_stats != NULL && log_stats->sd_ready) {
      snprintf(buf, sizeof(buf), "SD: Waiting pkt");
    } else {
      snprintf(buf, sizeof(buf), "SD: No card");
    }
    oled_screen_display_text(buf, 0, 5, false);

    // Page 6: Storage status, saved count, and GPS fix indicator (or overflow)
    if (overflows > 0) {
      snprintf(buf, sizeof(buf), "Queue ovf: %lu", (unsigned long) overflows);
    } else {
      snprintf(buf, sizeof(buf), "SD:%-2.2s #%-3lu GPS%c", sd_tag,
               (unsigned long) saved_cnt, gps_fix ? '+' : '-');
    }
    oled_screen_display_text(buf, 0, 6, false);

    // Page 7: Bottom bar with button guide
    oled_screen_display_text("^Hlp vMod <Exit", 0, 7, true);
  } else {
    // --- Layout 128x32 (4 pages) ---
    snprintf(buf, sizeof(buf), "SURV [%-5.5s]%2dpt", prof, score);
    oled_screen_display_text(buf, 0, 0, true);

    if (has_ev) {
      snprintf(buf, sizeof(buf), "%-12.12s T%u", pkt_name,
               (unsigned) last_ev->tier);
    } else {
      snprintf(buf, sizeof(buf), "Lvl:%-7.7s %c", lvl_badge, spin);
    }
    oled_screen_display_text(buf, 0, 1, alert_invert);

    if (has_ev) {
      snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X #%lu",
               last_ev->mac[0], last_ev->mac[1], last_ev->mac[2],
               last_ev->mac[3], last_ev->mac[4], last_ev->mac[5],
               (unsigned long) saved_cnt);
    } else {
      snprintf(buf, sizeof(buf), "SD:%-2.2s #%lu G:%c", sd_tag,
               (unsigned long) saved_cnt, gps_fix ? '+' : '-');
    }
    oled_screen_display_text(buf, 0, 2, false);

    if (has_ev && last_ev->proto == SURV_PROTO_WIFI) {
      snprintf(buf, sizeof(buf), "%ddBm C%-2u %-4.4s", last_ev->rssi,
               (unsigned) channel, auth_short(last_ev));
    } else if (channel > 0) {
      snprintf(buf, sizeof(buf), "WiFi Ch%-2u GPS%c", (unsigned) channel,
               gps_fix ? '+' : '-');
    } else {
      snprintf(buf, sizeof(buf), "BLE 2.4G  GPS%c", gps_fix ? '+' : '-');
    }
    oled_screen_display_text(buf, 0, 3, false);
  }

  oled_screen_display_show();
}

static const char* const HELP_LINES[] = {
    "= SURVEILLANCE =",
    "Passive cam &",
    "tracker detect.",
    "",
    "Flock/ALPR works",
    "in US & Canada.",
    "Score 0 CLEAR is",
    "normal elsewhere",
    "",
    "SD signatures:",
    "surveil/",
    "signatures.csv",
    "",
    "Controls:",
    "^:Help   v:Mode",
    ">:Scan   <:Exit",
};

void surveillance_screens_show_help(uint8_t page) {
  oled_screen_clear();
  uint8_t rows = oled_screen_get_pages();
  uint8_t start = page * rows;
  for (uint8_t i = 0; i < rows && (start + i) < 16; i++) {
    bool inv = (start + i == 0);
    oled_screen_display_text((char*) HELP_LINES[start + i], 0, i, inv);
  }
  oled_screen_display_show();
}

void surveillance_screens_show_radio_busy(void) {
  oled_screen_clear();
  oled_screen_display_text("! RADIO BUSY !", 0, 1, true);
  oled_screen_display_text("802.15.4 active", 0, 3, false);
  oled_screen_display_text("Restart Minino", 0, 5, false);
  oled_screen_display_show();
}

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "surv_types.h"
#include "surveillance_log.h"

void surveillance_screens_show_status(uint8_t score,
                                      const char* profile,
                                      const char* last_label,
                                      const surv_event_t* last_ev,
                                      uint8_t channel,
                                      bool gps_fix,
                                      const surv_log_stats_t* log_stats,
                                      uint32_t overflows);

void surveillance_screens_show_help(uint8_t page);

void surveillance_screens_show_radio_busy(void);

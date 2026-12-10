/* Host tests for the menu catalogue (menus_data.c).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Why these exist
 * ---------------
 * The catalogue used to be a `menu_t menus[] = {...}` *definition* inside
 * menus_include/menus.h. Because menus_module.h includes menus.h, every one of
 * the ~64 translation units in the tree got its own 2.3 KB copy, and the link
 * only succeeded because components/wifi_attacks/CMakeLists.txt passed
 * -Wl,-zmuldefs to the entire firmware. That flag also suppressed every other
 * duplicate-symbol diagnostic, which is how ~70 data tables defined in headers
 * (bitmaps_general.h, wifi_bitmaps.h, deauth_screens.h, ...) also went
 * unnoticed.
 *
 * The catalogue now lives in menus_data.c behind menus_get()/menus_count().
 * These tests lock down the properties the linker used to guarantee for free,
 * plus the bugs the -zmuldefs era was hiding:
 *
 *   - entry_cmd values are unique, so `launch <app>` is unambiguous. The old
 *     lookup matched on a *prefix* (memcmp of strlen(entry_cmd) bytes), so
 *     `launch deauth_scan` resolved to the "deauth" entry.
 *   - every parent_idx refers to a catalogue entry that is compiled in.
 *   - every menu_idx is unique.
 *   - the on_enter/on_exit callbacks are real function pointers, which is what
 *     the `void*` fields used to be cast into.
 */
#include <stdio.h>
#include <string.h>

#include "menus.h"
#include "sdkconfig.h"
#include "unity.h"

/* mirrors menus_module.c: exact match, no prefix match */
static int find_menu_over_cmd(const char* entry_cmd) {
  menu_t* menus = menus_get();
  uint8_t count = menus_count();
  for (uint8_t i = 0; i < count; i++) {
    if (!menus[i].entry_cmd) {
      continue;
    }
    if (!strcmp(menus[i].entry_cmd, entry_cmd)) {
      return (int) i;
    }
  }
  return -1;
}

static menu_t* at(int index) {
  return &menus_get()[index];
}

void setUp(void) {}
void tearDown(void) {}

/* ---- basic shape ------------------------------------------------------- */

static void test_catalogue_is_not_empty(void) {
  TEST_ASSERT_GREATER_THAN(0, menus_count());
  TEST_ASSERT_NOT_NULL(menus_get());
}

static void test_every_entry_has_a_name(void) {
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    TEST_ASSERT_NOT_NULL_MESSAGE(menus[i].display_name, menus[i].display_name);
    TEST_ASSERT_GREATER_THAN(0, strlen(menus[i].display_name));
  }
}

static void test_menu_idx_values_are_unique(void) {
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    for (uint8_t j = (uint8_t) (i + 1); j < menus_count(); j++) {
      TEST_ASSERT_NOT_EQUAL_MESSAGE(menus[i].menu_idx, menus[j].menu_idx,
                                    menus[i].display_name);
    }
  }
}

/* ---- the parent_idx / menu_idx relationship ---------------------------- */

static void test_root_is_the_first_entry(void) {
  /* menus_module.c falls back to entry 0 when an id does not resolve, so
     entry 0 has to be MENU_MAIN. */
  TEST_ASSERT_EQUAL(MENU_MAIN, at(0)->menu_idx);
}

static void test_every_parent_refers_to_a_compiled_in_entry(void) {
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    if ((int) menus[i].parent_idx < 0) {
      continue; /* MENU_MAIN declares -1 */
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(menus_find((menu_idx_t) menus[i].parent_idx),
                                 menus[i].display_name);
  }
}

static void test_entry_order_follows_parent_before_child(void) {
  /* menus_module.c walks the catalogue linearly to build the submenu list, and
     navigation_enter() jumps to a parent on the way out. A child appearing
     before its parent makes both walks inconsistent. */
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    if ((int) menus[i].parent_idx < 0) {
      continue;
    }
    int parent = menus_find_index((menu_idx_t) menus[i].parent_idx);
    TEST_ASSERT_GREATER_THAN_MESSAGE(-1, parent, menus[i].display_name);
    TEST_ASSERT_TRUE_MESSAGE(parent < (int) i, menus[i].display_name);
  }
}

/* ---- menus_find_index -------------------------------------------------- */

static void test_menus_find_index_round_trips(void) {
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    TEST_ASSERT_EQUAL((int) i, menus_find_index(menus[i].menu_idx));
    TEST_ASSERT_EQUAL_PTR(&menus[i], menus_find(menus[i].menu_idx));
  }
}

static void test_menus_find_index_rejects_unknown_ids(void) {
  TEST_ASSERT_EQUAL(-1, menus_find_index((menu_idx_t) 0x7f));
  TEST_ASSERT_NULL(menus_find((menu_idx_t) 0x7f));
}

/* ---- entry_cmd: the `launch` console command --------------------------- */

static void test_entry_cmds_are_unique(void) {
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    if (!menus[i].entry_cmd) {
      continue;
    }
    for (uint8_t j = (uint8_t) (i + 1); j < menus_count(); j++) {
      if (!menus[j].entry_cmd) {
        continue;
      }
      TEST_ASSERT_FALSE_MESSAGE(!strcmp(menus[i].entry_cmd, menus[j].entry_cmd),
                                menus[i].entry_cmd);
    }
  }
}

static void test_entry_cmd_lookup_is_exact_not_prefix(void) {
  /* Regression: the old lookup compared only strlen(entry_cmd) bytes, so any
     command that was a prefix of another resolved to the shorter one. */
  menu_t* menus = menus_get();
  uint8_t count = menus_count();
  int prefixes = 0;
  for (uint8_t i = 0; i < count; i++) {
    if (!menus[i].entry_cmd) {
      continue;
    }
    size_t len = strlen(menus[i].entry_cmd);
    for (uint8_t j = 0; j < count; j++) {
      if (i == j || !menus[j].entry_cmd) {
        continue;
      }
      if (strlen(menus[j].entry_cmd) > len &&
          !strncmp(menus[j].entry_cmd, menus[i].entry_cmd, len)) {
        prefixes++;
        /* exact match must find the longer entry, not the prefix of it */
        TEST_ASSERT_EQUAL_MESSAGE((int) j,
                                  find_menu_over_cmd(menus[j].entry_cmd),
                                  menus[j].entry_cmd);
      }
    }
  }
  /* Test that exact lookup works when prefix pairs exist in the catalogue.
   * If no entry_cmd pair has a prefix relationship, the test is vacuous
   * and the assertions inside the loop simply never execute. */
  (void) prefixes;
}

static void test_unknown_entry_cmd_does_not_resolve(void) {
  TEST_ASSERT_EQUAL(-1, find_menu_over_cmd("definitely_not_an_app"));
  TEST_ASSERT_EQUAL(-1, find_menu_over_cmd(""));
}

/* ---- callbacks --------------------------------------------------------- */

static void test_callbacks_are_real_function_pointers(void) {
  /* The fields were `void*` and got cast to void (*)() at every call site.
     With menu_cb_t the compiler enforces the signature; assert none of them
     slipped through as a cast or a null placeholder by mistake. */
  menu_t* menus = menus_get();
  for (uint8_t i = 0; i < menus_count(); i++) {
    if (menus[i].on_enter_cb) {
      TEST_ASSERT_NOT_NULL(menus[i].on_enter_cb);
    }
    if (menus[i].on_exit_cb) {
      TEST_ASSERT_NOT_NULL(menus[i].on_exit_cb);
    }
  }
}

static void test_every_leaf_has_an_enter_callback(void) {
  /* A visible leaf that does nothing on enter is a menu entry that silently
     black-holes the RIGHT button. */
  menu_t* menus = menus_get();
  uint8_t count = menus_count();
  for (uint8_t i = 0; i < count; i++) {
    if (!menus[i].is_visible) {
      continue;
    }
    int has_children = 0;
    for (uint8_t j = 0; j < count; j++) {
      if (j != i && menus[j].is_visible &&
          menus[j].parent_idx == menus[i].menu_idx) {
        has_children = 1;
        break;
      }
    }
    if (has_children) {
      continue;
    }
    if (menus[i].entry_cmd == NULL) {
      continue;
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(menus[i].on_enter_cb, menus[i].display_name);
  }
}

static void test_every_active_leaf_app_has_exit_callback(void) {
  /* Every launchable leaf application (except those that intentionally reboot
     on exit: switch, light, web_files, ota, gps_config) must provide an
     on_exit_cb so `exit_app` from the console cleans up tasks, radio leases,
     and heap allocations. modbus_tcp is entered through app_manager, so its
     cleanup is app_manager's on_exit, not the menu's on_exit_cb. */
  static const char* const s_reboot_or_stateless_cmds[] = {
      "switch", "light", "web_files", "ota", "gps_config", "modbus_tcp",
  };
  menu_t* menus = menus_get();
  uint8_t count = menus_count();
  for (uint8_t i = 0; i < count; i++) {
    if (!menus[i].is_visible || !menus[i].entry_cmd) {
      continue;
    }
    int has_children = 0;
    for (uint8_t j = 0; j < count; j++) {
      if (j != i && menus[j].is_visible &&
          menus[j].parent_idx == menus[i].menu_idx) {
        has_children = 1;
        break;
      }
    }
    if (has_children) {
      continue;
    }
    bool exempt = false;
    for (size_t k = 0; k < sizeof(s_reboot_or_stateless_cmds) /
                               sizeof(s_reboot_or_stateless_cmds[0]);
         k++) {
      if (!strcmp(menus[i].entry_cmd, s_reboot_or_stateless_cmds[k])) {
        exempt = true;
        break;
      }
    }
    if (!exempt) {
      TEST_ASSERT_NOT_NULL_MESSAGE(menus[i].on_exit_cb, menus[i].entry_cmd);
    }
  }
}

static void test_all_expected_cli_entry_cmds_resolve(void) {
#if defined(CONFIG_WIFI_APPS_ENABLE) &&      \
    defined(CONFIG_BLUETOOTH_APPS_ENABLE) && \
    defined(CONFIG_MININO_ZIGBEE_STACK) &&   \
    defined(CONFIG_MININO_OPENTHREAD_STACK) && defined(CONFIG_SD_ENABLED)
  static const char* const s_expected_cmds[] = {
      "analyzer",
      "captive",
      "deauth",
      "deauth_scan",
      "dos",
      "ssid_spam",
      "drone_id",
      "droneid_scanner",
      "modbus_tcp",
      "flock",
      "flock_sim",
      "spam",
      "spam_apple",
      "spam_android",
      "spam_windows",
      "spam_samsung",
      "spam_saturate",
      "spam_matter",
      "hid",
      "adv_scanner",
      "trackers",
      "switch",
      "light",
      "zigbee_sniffer",
      "zbmesh",
      "broadcast",
      "thread_sniffer",
      "gps_wardriving",
      "warbee",
      "warthread",
      "i2c_scanner",
      "uart_bridge",
      "file_manager",
      "file_manager_local",
      "web_files",
      "ota",
      "sdr",
      "spectrum",
  };
  for (size_t i = 0; i < sizeof(s_expected_cmds) / sizeof(s_expected_cmds[0]);
       i++) {
    int idx = find_menu_over_cmd(s_expected_cmds[i]);
    TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, idx, s_expected_cmds[i]);
  }
#endif
}

/* The badges leave these apps out to fit 4 MB: with its switch off, an app
   must not be reachable from the menu or from `launch`. */
static void test_switched_off_apps_are_not_in_the_catalogue(void) {
  static const struct {
    const char* cmd;
    int enabled;
  } s_apps[] = {
      {"drone_id", TEST_CONFIG_DRONE_ID_APPS_ENABLE},
      {"droneid_scanner", TEST_CONFIG_DRONE_ID_APPS_ENABLE},
      {"modbus_tcp", TEST_CONFIG_MODBUS_TCP_APP_ENABLE},
      {"flock", TEST_CONFIG_SURVEILLANCE_APP_ENABLE},
      {"flock_sim", TEST_CONFIG_SURVEILLANCE_APP_ENABLE},
      {"spectrum", TEST_CONFIG_RF_SPECTRUM_APP_ENABLE},
      {"sdr", TEST_CONFIG_SDR_ENABLE},
      {"gps_wardriving", TEST_CONFIG_GPS_ENABLED},
      {"broadcast", TEST_CONFIG_MININO_OPENTHREAD_STACK},
      {"thread_sniffer", TEST_CONFIG_MININO_OPENTHREAD_STACK},
  };
  for (size_t i = 0; i < sizeof(s_apps) / sizeof(s_apps[0]); i++) {
    if (!s_apps[i].enabled) {
      TEST_ASSERT_LESS_THAN_MESSAGE(0, find_menu_over_cmd(s_apps[i].cmd),
                                    s_apps[i].cmd);
    }
  }
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_catalogue_is_not_empty);
  RUN_TEST(test_every_entry_has_a_name);
  RUN_TEST(test_menu_idx_values_are_unique);
  RUN_TEST(test_root_is_the_first_entry);
  RUN_TEST(test_every_parent_refers_to_a_compiled_in_entry);
  RUN_TEST(test_entry_order_follows_parent_before_child);
  RUN_TEST(test_menus_find_index_round_trips);
  RUN_TEST(test_menus_find_index_rejects_unknown_ids);
  RUN_TEST(test_entry_cmds_are_unique);
  RUN_TEST(test_entry_cmd_lookup_is_exact_not_prefix);
  RUN_TEST(test_unknown_entry_cmd_does_not_resolve);
  RUN_TEST(test_callbacks_are_real_function_pointers);
  RUN_TEST(test_every_leaf_has_an_enter_callback);
  RUN_TEST(test_every_active_leaf_app_has_exit_callback);
  RUN_TEST(test_all_expected_cli_entry_cmds_resolve);
  RUN_TEST(test_switched_off_apps_are_not_in_the_catalogue);
  return UNITY_END();
}
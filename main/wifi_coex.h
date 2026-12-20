#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Temporary WiFi *alongside* Thread, without a reboot. Triggered from the
 * management page (which stays reachable over Thread the whole time) or by 6x
 * clicks on any input. Joins as STA and hands in the Thread router role plus
 * the SRP fallback server for the duration, because WiFi and 802.15.4 share one
 * radio and Espressif only documents "STA + Thread end device" as supported.
 * Without stored credentials, or when they fail to connect within a minute, it
 * opens a SoftAP for the rest of the window instead — the entry point for a
 * device that is not commissioned yet, which would otherwise be unreachable
 * altogether. Closes itself after 10 minutes and restores the Thread role.
 * Pressing again while the window is open extends it to another 10 minutes. */
esp_err_t wifi_coex_start(void);

/* Close the temporary WiFi window early (teardown runs asynchronously). */
esp_err_t wifi_coex_stop(void);

/* Seconds left in the temporary WiFi window; 0 when it is not open or when
 * WiFi is "always on" (no deadline). */
int wifi_coex_seconds_left(void);

/* True while WiFi runs next to Thread, temporary or always on. */
bool wifi_coex_active(void);

/* WiFi next to Thread: off, the 10-minute window, or always on. "Always on" is
 * stored in NVS and restarted at boot; it never pauses the Lua scripts, so it
 * needs enough free heap for the WiFi driver next to the configured slots. */
typedef enum {
    WIFI_COEX_OFF    = 0,
    WIFI_COEX_TEMP   = 1,
    WIFI_COEX_ALWAYS = 2,
} wifi_coex_mode_t;

esp_err_t       wifi_coex_mode_set(wifi_coex_mode_t mode);
wifi_coex_mode_t wifi_coex_mode_get(void);
/* Start WiFi at boot when "always on" is stored. Call once Thread is attached
 * (or given up on). Returns true when WiFi was started. */
bool            wifi_coex_mode_boot(void);

/* True while the SoftAP fallback keeps Thread down on purpose, so a detached
 * Thread is expected and must not be treated as a fault. */
bool wifi_coex_thread_parked(void);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * OTA / WiFi module for the Shelly 1 Gen4 custom firmware.
 *
 * WiFi only ever runs next to Thread/Matter, in the temporary window from
 * wifi_coex_start() (6x clicks, or the button on the management page): no
 * reboot, closes itself after 10 minutes. Firmware updates go over whichever
 * interface is up — Matter OTA over Thread, an upload from the dashboard, or
 * ota_update_from_url() — so there is no dedicated WiFi-only OTA mode that
 * keeps the Matter stack down.
 *
 * On a failed update ESP-IDF rollback does not mark the new app as valid, and
 * after the third failed boot the bootloader reverts to the previous slot.
 */

/* Fetch the saved firmware URL and reboot into it on success. Needs a working
 * route to that URL, so open the temporary WiFi window first unless the server
 * is reachable over Thread. Returns ESP_ERR_INVALID_STATE without a saved
 * URL; the transfer itself runs in its own task. */
esp_err_t ota_update_from_url(void);

/* Mark current firmware as valid so ESP-IDF does not roll back.
 * Call after successful boot + Thread/Matter join. */
void ota_mark_app_valid(void);

#ifdef __cplusplus
}
#endif

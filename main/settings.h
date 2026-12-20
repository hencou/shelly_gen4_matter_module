#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Device settings in the NVS namespace "settings". */

/* Move settings from the "ota" namespace of firmware up to 1.7.4 (WiFi, SRP,
 * hostname, WiFi mode, keepalive, factory-reset flag; bench mode becomes UART
 * console + SW pull-up). Call right after nvs_flash_init / the NVS restore. */
void settings_migrate(void);

/* Read the cached flags and the hostname. Call after the factory reset check. */
void settings_load(void);

/* WiFi credentials + firmware URL. settings_wifi_get returns true when an SSID is stored. */
esp_err_t settings_wifi_set(const char *ssid, const char *password, const char *firmware_url);
bool      settings_wifi_get(char *ssid, size_t ssidlen, char *pass, size_t passlen,
                            char *url, size_t urllen);

/* SRP fallback server (applied at boot). */
bool      settings_srp_get(void);
esp_err_t settings_srp_set(bool on);

/* UART console: keep GPIO16/17 for UART0 instead of starting the Add-on
 * sensor tasks (only matters on models with an Add-on). Applied at boot. */
bool      settings_uart_console_get(void);
esp_err_t settings_uart_console_set(bool on);

/* SW inputs with an internal pull-up and active-low logic, for a module on a
 * 3.3 V bench with a button to GND instead of the mains-referenced input.
 * Models whose switch inputs are local buttons use a pull-up anyway. */
bool      settings_sw_pullup_get(void);
esp_err_t settings_sw_pullup_set(bool on);

/* WiFi "always on" next to Thread. */
bool      settings_wifi_always_get(void);
esp_err_t settings_wifi_always_set(bool on);

/* Binding keepalive interval; returns false when none is stored. */
bool      settings_keepalive_get(uint32_t *seconds);
esp_err_t settings_keepalive_set(uint32_t seconds);

/* Hostname (DHCP); default "shelly-XXXXXX" from the MAC. */
const char *settings_hostname_get(void);
esp_err_t   settings_hostname_set(const char *name);

/* Factory reset: flag it and reboot; the wipe itself runs at the next boot
 * (settings_factory_reset_at_boot, right after nvs_flash_init) before Matter and
 * OpenThread have any NVS handle open, so nothing writes into a half-erased
 * partition. */
esp_err_t settings_factory_reset_request(void);
/* Request + SRP deregister + esp_restart(); does not return on success. */
void      settings_factory_reset_and_reboot(const char *reason);
void      settings_factory_reset_at_boot(void);

/* NVS restore from a backup: the decoded partition image is staged in the
 * unused fs_0 partition (settings_nvs_restore_stage_*), and copied over the live nvs
 * partition at the next boot (settings_nvs_restore_at_boot) for the same reason the
 * factory reset is deferred. */
esp_err_t settings_nvs_restore_stage_begin(void);
esp_err_t settings_nvs_restore_stage_write(const void *data, size_t len);
esp_err_t settings_nvs_restore_stage_commit(void);
void      settings_nvs_restore_at_boot(void);

#ifdef __cplusplus
}
#endif

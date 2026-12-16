/*
 * Firmware update from a URL and rollback handling. WiFi next to Thread lives
 * in wifi_coex.c, the NVS settings in settings.c, the HTTP handlers and the
 * management dashboard in web_api.c.
 */

#include "ota.h"
#include "settings.h"
#include "shelly_boot.h"
#include "status_led.h"

#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_coexist.h"
#include "esp_coex_i154.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_app_format.h"
#include "esp_mac.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "lwip/tcpip.h"
#include "lwip/priv/tcp_priv.h"

static const char *TAG = "ota";


static esp_err_t do_ota_from_url(const char *url)
{
    ESP_LOGI(TAG, "starting OTA from %s", url);
    esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
        .crt_bundle_attach = NULL,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };
    esp_err_t err = esp_https_ota(&ota_cfg);
    if (err == ESP_OK) {
        /* esp_https_ota() already set the ESP-IDF otadata boot slot, which is
         * all the ESP-IDF bootloader needs. Only on devices still carrying the
         * stock Shelly OS loader do we additionally mirror the slot into its
         * SH0S boot-select (the stock loader ignores the IDF otadata format). */
        if (shelly_loader_present()) {
            const esp_partition_t *boot = esp_ota_get_boot_partition();
            if (boot) {
                int slot = (int)boot->subtype - (int)ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
                esp_err_t se = shelly_boot_switch_slot(slot);
                ESP_LOGI(TAG, "OTA OK: SH0S boot-select app_%d -> %s",
                         slot, esp_err_to_name(se));
            }
        }
        ESP_LOGI(TAG, "OTA OK, rebooting");
        return ESP_OK;
    }
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
    return err;
}

/* Fetch the saved firmware URL over whichever interface is up. Runs in its own
 * task: esp_https_ota() blocks for the whole transfer, and it reboots on
 * success, so it must not sit on the HTTP server task that answered the
 * request. */
static void ota_url_task(void *arg)
{
    (void)arg;
    char ssid[33] = {0}, pass[65] = {0}, url[256] = {0};
    settings_wifi_get(ssid, sizeof(ssid), pass, sizeof(pass), url, sizeof(url));
    if (!url[0]) {
        ESP_LOGE(TAG, "update from URL: no firmware URL saved");
        vTaskDelete(NULL);
        return;
    }
    if (do_ota_from_url(url) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    vTaskDelete(NULL);
}

esp_err_t ota_update_from_url(void)
{
    char ssid[33] = {0}, pass[65] = {0}, url[256] = {0};
    settings_wifi_get(ssid, sizeof(ssid), pass, sizeof(pass), url, sizeof(url));
    if (!url[0]) return ESP_ERR_INVALID_STATE;

    status_led_set(STATUS_LED_FAST_BLINK);
    if (xTaskCreate(ota_url_task, "ota_url", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "update from URL: task create failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void ota_mark_app_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK) {
        if (state == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "current app marked valid (rollback canceled)");
        }
    }
}

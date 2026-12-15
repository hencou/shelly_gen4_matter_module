/*
 * HTTP API handlers + management dashboard.
 * Extracted from ota.c for maintainability.
 */

#include "web_api.h"
#include "ota.h"
#include "settings.h"
#include "wifi_coex.h"
#include "shelly_boot.h"
#include "stock_restore.h"
#include "stock_fw.h"
#include "app_config.h"
#include "hw_config.h"
#include "power_meter.h"
#include "ade7953.h"
#include "strip_meter.h"
#include "relay.h"
#include "chip_temp.h"
#include "board_temp.h"
#include "sensors.h"
#include "log_buffer.h"
#include "script_engine.h"
#include "dashboard_html.h"
#include "matter_device.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_mac.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/temperature_sensor.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "lua.h"
#include "lauxlib.h"

#include "esp_partition.h"
#include "mbedtls/base64.h"


static const char *TAG = "web_api";

/* Read the whole request body; httpd_req_recv() returns one socket read, which
 * for bodies larger than a TCP segment is only the first fragment.
 * Returns the length, 0 on empty body, -1 on error, -2 if it does not fit. */
static int recv_body(httpd_req_t *req, char *buf, size_t size)
{
    size_t total = req->content_len;
    if (total == 0) return 0;
    if (total >= size) return -2;

    size_t got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    buf[got] = '\0';
    return (int)got;
}

/* ---------- HTTP handlers ---------- */

static esp_err_t form_get(httpd_req_t *req)
{
    return httpd_resp_send(req, MGMT_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t api_settings_get(httpd_req_t *req)
{
    char ssid[33] = {0}, pass[65] = {0}, url[256] = {0};
    bool have = settings_wifi_get(ssid, sizeof(ssid), pass, sizeof(pass),
                                     url, sizeof(url));
#ifdef DEFAULT_WIFI_SSID
    if (!have) {
        strncpy(ssid, DEFAULT_WIFI_SSID, sizeof(ssid) - 1);
#ifdef DEFAULT_WIFI_PASS
        strncpy(pass, DEFAULT_WIFI_PASS, sizeof(pass) - 1);
#endif
#ifdef DEFAULT_OTA_URL
        strncpy(url, DEFAULT_OTA_URL, sizeof(url) - 1);
#endif
    }
#endif
    (void)have;
    static char json[512];
    snprintf(json, sizeof(json),
        "{\"ssid\":\"%s\",\"pass\":\"%s\",\"url\":\"%s\",\"hostname\":\"%s\",\"version\":\"%s\"}",
        ssid, pass, url, settings_hostname_get(),
        esp_app_get_description()->version);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:  return "Power-on";
        case ESP_RST_SW:      return "Software";
        case ESP_RST_PANIC:   return "Panic/exception";
        case ESP_RST_INT_WDT: return "Interrupt watchdog";
        case ESP_RST_TASK_WDT:return "Task watchdog";
        case ESP_RST_WDT:     return "Other watchdog";
        case ESP_RST_DEEPSLEEP:return "Deep sleep";
        case ESP_RST_BROWNOUT:return "Brownout";
        case ESP_RST_SDIO:    return "SDIO";
        default:              return "Unknown";
    }
}

/* Logical input state with the profile polarity, plus the raw pin level. */
static void input_state_str(input_id_t id, char *out, size_t len)
{
    int pressed = button_input_pressed(id);
    if (pressed < 0) {
        snprintf(out, len, "N/A");
        return;
    }
    int gpio = button_input_gpio(id);
    snprintf(out, len, "%s (GPIO%d=%d)", pressed ? "PRESSED" : "RELEASED",
             gpio, gpio_get_level(gpio));
}

static esp_err_t api_hardware_get(httpd_req_t *req)
{
    static char json[2048];
    int pos = 0;

    const esp_app_desc_t *app = esp_app_get_description();

    esp_chip_info_t ci;
    esp_chip_info(&ci);

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    wifi_mode_t wmode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&wmode);
    const char *wmode_str = (wmode == WIFI_MODE_STA) ? "STA" :
                            (wmode == WIFI_MODE_AP)  ? "SoftAP" :
                            (wmode == WIFI_MODE_APSTA) ? "APSTA" : "N/A";
    char rssi_str[24] = "N/A";
    if (wmode == WIFI_MODE_STA || wmode == WIFI_MODE_APSTA) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            snprintf(rssi_str, sizeof(rssi_str), "%d dBm", ap.rssi);
        }
    }

    int64_t up_us = esp_timer_get_time();
    int up_s  = (int)(up_us / 1000000);
    int up_h  = up_s / 3600;
    int up_m  = (up_s % 3600) / 60;
    int up_ss = up_s % 60;

    /* The largest free block and the low-water mark say more than the total:
     * WiFi and TLS need contiguous blocks, so a fragmented heap fails while the
     * total still looks healthy. */
    uint32_t heap      = esp_get_free_heap_size();
    uint32_t heap_min  = esp_get_minimum_free_heap_size();
    size_t   heap_max  = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

    char ctemp_str[32] = "N/A";
    {
        float t;
        if (chip_temp_read(&t)) {
            snprintf(ctemp_str, sizeof(ctemp_str), "%.1f C", t);
        }
    }

    const char *rst = reset_reason_str(esp_reset_reason());

    const hw_profile_t *hw = hw_profile();

    char btemp_str[64];
    {
        float t;
        if (hw->ntc_gpio < 0) {
            snprintf(btemp_str, sizeof(btemp_str), "N/A (no NTC)");
        } else if (!board_temp_read(&t)) {
            snprintf(btemp_str, sizeof(btemp_str), "not read (GPIO%d)", hw->ntc_gpio);
        } else if (board_temp_overheated()) {
            snprintf(btemp_str, sizeof(btemp_str), "%.1f C (OVERHEAT, relays switched off)", t);
        } else {
            snprintf(btemp_str, sizeof(btemp_str), "%.1f C", t);
        }
    }


    char ana_str[32];
    char temp_str[64];
    if (!hw->has_addon) {
        snprintf(ana_str, sizeof(ana_str), "N/A (no Add-on)");
        snprintf(temp_str, sizeof(temp_str), "N/A (no Add-on)");
    } else if (settings_uart_console_get()) {
        snprintf(ana_str, sizeof(ana_str), "N/A (UART console)");
        snprintf(temp_str, sizeof(temp_str), "N/A (UART console)");
    } else if (!sensors_own_uart0_pins()) {
        snprintf(ana_str, sizeof(ana_str), "N/A (UART0 console)");
        snprintf(temp_str, sizeof(temp_str), "N/A (UART0 console until reboot)");
    } else {
        /* Report the values the sensor tasks already read. Probing the 1-Wire
         * bus here would race temp_task and miss the DS18B20 presence pulse. */
        int duty = sensors_occupancy_duty();
        if (duty < 0) {
            snprintf(ana_str, sizeof(ana_str), "N/A");
        } else {
            snprintf(ana_str, sizeof(ana_str), "%d%% duty (%s)",
                     duty, duty >= 25 ? "occupied" : "clear");
        }

        int16_t centi;
        if (sensors_temp_get_centi(&centi)) {
            int deg  = centi / 100;
            int frac = centi < 0 ? -(centi % 100) : (centi % 100);
            snprintf(temp_str, sizeof(temp_str), "%d.%02d C", deg, frac);
        } else {
            snprintf(temp_str, sizeof(temp_str), "not read: %s", sensors_temp_error());
        }
    }

    char dig_str[40];
    if (button_input_pressed(INPUT_DIGITAL) >= 0) {
        int dig_gpio = button_input_gpio(INPUT_DIGITAL);
        snprintf(dig_str, sizeof(dig_str), "%s (GPIO%d=%d)",
                 button_input_pressed(INPUT_DIGITAL) ? "CLOSED" : "OPEN",
                 dig_gpio, gpio_get_level(dig_gpio));
    } else {
        snprintf(dig_str, sizeof(dig_str), hw->has_addon ? "N/A (pin unknown on this model)" : "N/A (no Add-on)");
    }

    char power_str[200];
    if (hw->pm_type == PM_ADE7953) {
        power_meter_reading_t a, b;
        bool ha = ade7953_get(0, &a), hb = ade7953_get(1, &b);
        if (ha || hb) {
            snprintf(power_str, sizeof(power_str),
                     "A: %.1f V, %.3f A, %.1f W, %.1f Wh | B: %.3f A, %.1f W, %.1f Wh (%.2f Hz)",
                     a.voltage_v, a.current_a, a.power_w, a.energy_wh,
                     b.current_a, b.power_w, b.energy_wh, a.frequency_hz);
        } else {
            snprintf(power_str, sizeof(power_str), "waiting for ADE7953...");
        }
    } else if (hw->pm_type == PM_STRIP_SPI) {
        strip_meter_status(power_str, sizeof(power_str));
    } else if (hw->pm_type == PM_BL0942) {
        power_meter_reading_t pm;
        if (power_meter_get(&pm)) {
            snprintf(power_str, sizeof(power_str),
                     "%.1f V, %.3f A, %.1f W, %.1f Wh, %.2f Hz",
                     pm.voltage_v, pm.current_a, pm.power_w, pm.energy_wh,
                     pm.frequency_hz);
        } else {
            snprintf(power_str, sizeof(power_str), "waiting for BL0942...");
        }
    } else {
        snprintf(power_str, sizeof(power_str), "N/A (no power meter)");
    }

    /* Relay state: 2 channels on the 2PM, none on the i4. */
    char relay_str[64];
    if (relay_channel_count() == 0) {
        snprintf(relay_str, sizeof(relay_str), "N/A (no relay)");
    } else if (relay_channel_count() == 4) {
        snprintf(relay_str, sizeof(relay_str), "ch1=%s, ch2=%s, ch3=%s, ch4=%s",
                 relay_get_ch(0) ? "ON" : "OFF", relay_get_ch(1) ? "ON" : "OFF",
                 relay_get_ch(2) ? "ON" : "OFF", relay_get_ch(3) ? "ON" : "OFF");
    } else if (relay_channel_count() >= 2) {
        snprintf(relay_str, sizeof(relay_str), "ch1=%s, ch2=%s",
                 relay_get_ch(0) ? "ON" : "OFF", relay_get_ch(1) ? "ON" : "OFF");
    } else {
        snprintf(relay_str, sizeof(relay_str), "%s", relay_get_ch(0) ? "ON" : "OFF");
    }

    char sw_str[HW_MAX_SWITCHES][40], btn_str[40];
    for (int i = 0; i < HW_MAX_SWITCHES; i++)
        input_state_str((input_id_t)(INPUT_SW1 + i), sw_str[i], sizeof(sw_str[i]));
    input_state_str(INPUT_BTN, btn_str, sizeof(btn_str));

    char wifi_temp_str[48];
    int coex_left = wifi_coex_seconds_left();
    if (wifi_coex_mode_get() == WIFI_COEX_ALWAYS) {
        snprintf(wifi_temp_str, sizeof(wifi_temp_str), "ALWAYS ON");
    } else if (coex_left > 0) {
        snprintf(wifi_temp_str, sizeof(wifi_temp_str), "ON (%d s left)", coex_left);
    } else {
        snprintf(wifi_temp_str, sizeof(wifi_temp_str), "OFF");
    }

    pos = snprintf(json, sizeof(json),
        "{\"firmware\":\"%s (%s %s)\","
        "\"device_type\":\"%s\","
        "\"device_type_id\":%d,"
        "\"chip\":\"ESP32-C6 rev %d, %d core(s)\","
        "\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
        "\"wifi_mode\":\"%s\","
        "\"wifi_rssi\":\"%s\","
        "\"uptime\":\"%dh %02dm %02ds\","
        "\"free_heap\":\"%lu bytes (largest block %lu, min ever %lu)\","
        "\"chip_temp\":\"%s\","
        "\"board_temp\":\"%s\","
        "\"reset_reason\":\"%s\","
        "\"uart_console\":\"%s\","
        "\"sw_pullup\":\"%s\","
        "\"srp_mode\":\"%s\","
        "\"wifi_temp\":\"%s\","
        "\"keepalive_s\":%lu,"
        "\"sw1\":\"%s\","
        "\"sw2\":\"%s\","
        "\"sw3\":\"%s\","
        "\"sw4\":\"%s\","
        "\"btn\":\"%s\","
        "\"relay\":\"%s\","
        "\"digital_in\":\"%s\","
        "\"analog_in\":\"%s\","
        "\"temperature\":\"%s\","
        "\"power\":\"%s\"}",
        app->version, app->date, app->time,
        hw->name, (int)hw->type,
        ci.revision, ci.cores,
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
        wmode_str,
        rssi_str,
        up_h, up_m, up_ss,
        (unsigned long)heap, (unsigned long)heap_max, (unsigned long)heap_min,
        ctemp_str,
        btemp_str,
        rst,
        settings_uart_console_get() ? "ON" : "OFF",
        settings_sw_pullup_get() ? "ON" : "OFF",
        settings_srp_get() ? "ON" : "OFF",
        wifi_temp_str,
        (unsigned long)matter_keepalive_interval_get(),
        sw_str[0], sw_str[1], sw_str[2], sw_str[3],
        btn_str,
        relay_str,
        dig_str,
        ana_str,
        temp_str,
        power_str);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, pos);
}

/* UART console and SW pull-up are read at boot, so toggling restarts. */
static esp_err_t api_uart_console_post(httpd_req_t *req)
{
    settings_uart_console_set(!settings_uart_console_get());
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t api_sw_pullup_post(httpd_req_t *req)
{
    settings_sw_pullup_set(!settings_sw_pullup_get());
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* Binding keepalive interval in seconds; 0 disables the probing. */
static esp_err_t api_keepalive_post(httpd_req_t *req)
{
    char body[64] = { 0 };
    int len = recv_body(req, body, sizeof(body));
    if (len == -2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large");
        return ESP_FAIL;
    }
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }
    cJSON *sec = cJSON_GetObjectItem(root, "seconds");
    if (!cJSON_IsNumber(sec)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing seconds");
        return ESP_FAIL;
    }
    double v = sec->valuedouble;
    cJSON_Delete(root);

    /* Below a minute the radio traffic outweighs the benefit. */
    if (v != 0 && (v < 60 || v > 86400)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "seconds must be 0 or 60..86400");
        return ESP_FAIL;
    }

    if (matter_keepalive_interval_set((uint32_t)v) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t api_srp_mode_post(httpd_req_t *req)
{
    bool new_val = !settings_srp_get();
    settings_srp_set(new_val);
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t api_hw_config_get(httpd_req_t *req)
{
    char json[1024];
    int pos = 0;
    const hw_profile_t *cur = hw_profile();

    pos += snprintf(json + pos, sizeof(json) - pos,
                    "{\"selected\":%d,\"types\":[", (int)cur->type);
    for (int i = 0; i < HW_TYPE_COUNT; i++) {
        const hw_profile_t *p = hw_profile_for((hw_device_type_t)i);
        pos += snprintf(json + pos, sizeof(json) - pos,
                        "%s{\"id\":%d,\"name\":\"%s\",\"pm\":%s,\"addon\":%s}",
                        i ? "," : "", i, p->name,
                        p->pm_type != PM_NONE ? "true" : "false",
                        p->has_addon ? "true" : "false");
    }
    pos += snprintf(json + pos, sizeof(json) - pos, "]}");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, pos);
}

static esp_err_t api_hw_config_post(httpd_req_t *req)
{
    char body[128] = { 0 };
    int len = recv_body(req, body, sizeof(body));
    if (len == -2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large");
        return ESP_FAIL;
    }
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsNumber(type)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing type");
        return ESP_FAIL;
    }
    int t = type->valueint;
    cJSON_Delete(root);

    if (t < 0 || t >= HW_TYPE_COUNT) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "type out of range");
        return ESP_FAIL;
    }

    esp_err_t err = hw_device_type_set((hw_device_type_t)t);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t api_restart_post(httpd_req_t *req)
{
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* WiFi STA alongside Thread, without a reboot. Query ?mode=off|temp|always:
 * close the window, open it for 10 minutes (6x clicks do the same), or keep
 * WiFi on permanently (stored in NVS, restarted at boot). Without a mode the
 * request toggles the 10-minute window. Matter and the Thread management page
 * keep running throughout. */
static esp_err_t api_wifi_coex_post(httpd_req_t *req)
{
    char qs[32] = {0}, mode[8] = {0};
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK)
        httpd_query_key_value(qs, "mode", mode, sizeof(mode));

    wifi_coex_mode_t want;
    const char *msg;
    if (strcmp(mode, "off") == 0) {
        want = WIFI_COEX_OFF;    msg = "WiFi off";
    } else if (strcmp(mode, "always") == 0) {
        want = WIFI_COEX_ALWAYS; msg = "WiFi always on next to Thread (kept after reboot)";
    } else if (strcmp(mode, "temp") == 0 || wifi_coex_mode_get() == WIFI_COEX_OFF) {
        want = WIFI_COEX_TEMP;   msg = "WiFi enabled for 10 minutes, Thread stays up";
    } else {
        want = WIFI_COEX_OFF;    msg = "Closing the WiFi window";
    }

    esp_err_t err = wifi_coex_mode_set(want);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "409 Conflict");
        if (want == WIFI_COEX_ALWAYS && err == ESP_ERR_INVALID_STATE)
            return httpd_resp_sendstr(req, "Always on needs a commissioned device: "
                                           "commission it over BLE first, use 10 min "
                                           "until then");
        return httpd_resp_sendstr(req, esp_err_to_name(err));
    }
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t api_factory_reset_post(httpd_req_t *req)
{
    esp_err_t err = settings_factory_reset_request();
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, esp_err_to_name(err));
    }
    httpd_resp_sendstr(req, "OK");
    ESP_LOGW(TAG, "Factory reset via web: nvs is wiped at the next boot");
    /* Hand the SRP name back first: the wipe takes the client key with it, and
     * the server would otherwise refuse the same host name under the new key. */
    matter_srp_deregister(3000);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static void erase_nvs_namespace(const char *ns)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

static esp_err_t api_commission_post(httpd_req_t *req)
{
    httpd_resp_sendstr(req, "OK");
    ESP_LOGW(TAG, "Commission mode: removing Matter fabrics and rebooting into BLE pairing");
    /* Release the SRP registration while the current client key is still valid. */
    matter_srp_deregister(3000);
    /* Delete fabrics via the CHIP FabricTable API — partition-agnostic, so it
     * works whether the KVS lives in the "nvs" partition or a dedicated
     * "chip_kvs" partition (old-layout devices). */
    matter_delete_all_fabrics();
    /* Also wipe the residual Matter NVS namespaces so no stale config/counters
     * survive — keeps WiFi/scripts (in the "settings" namespace) untouched. */
    erase_nvs_namespace("chip-kvs");
    erase_nvs_namespace("chip-config");
    erase_nvs_namespace("chip-counters");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* Helper: send a JSON-escaped string via chunked response */
static void send_json_escaped(httpd_req_t *req, const char *s)
{
    char buf[128];
    int pos = 0;
    for (; *s; s++) {
        if (pos > (int)sizeof(buf) - 8) {
            httpd_resp_send_chunk(req, buf, pos);
            pos = 0;
        }
        if (*s == '"' || *s == '\\') { buf[pos++] = '\\'; buf[pos++] = *s; }
        else if (*s == '\n') { buf[pos++] = '\\'; buf[pos++] = 'n'; }
        else if (*s == '\r') { buf[pos++] = '\\'; buf[pos++] = 'r'; }
        else if (*s == '\t') { buf[pos++] = '\\'; buf[pos++] = 't'; }
        else buf[pos++] = *s;
    }
    if (pos > 0) httpd_resp_send_chunk(req, buf, pos);
}

static esp_err_t api_backup_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"shelly1gen4_backup.json\"");

    char ssid[33] = {0}, pass[65] = {0}, url[256] = {0};
    settings_wifi_get(ssid, sizeof(ssid), pass, sizeof(pass),
                         url, sizeof(url));

    char hdr[768];
    snprintf(hdr, sizeof(hdr),
        "{\"version\":5,"
        "\"settings\":{\"ssid\":\"%s\",\"pass\":\"%s\",\"url\":\"%s\","
        "\"hostname\":\"%s\","
        "\"srp_mode\":%s,\"wifi_always\":%s,\"keepalive_s\":%lu,"
        "\"uart_console\":%s,\"sw_pullup\":%s},"
        "\"scripts\":[",
        ssid, pass, url, settings_hostname_get(),
        settings_srp_get() ? "true" : "false",
        settings_wifi_always_get() ? "true" : "false",
        (unsigned long)matter_keepalive_interval_get(),
        settings_uart_console_get() ? "true" : "false",
        settings_sw_pullup_get() ? "true" : "false");
    httpd_resp_send_chunk(req, hdr, strlen(hdr));

    for (int i = 0; i < SCRIPT_MAX_SLOTS; i++) {
        script_slot_config_t cfg;
        script_slot_get((uint8_t)i, &cfg);

        char slot_hdr[128];
        snprintf(slot_hdr, sizeof(slot_hdr),
            "%s{\"slot\":%d,\"type\":%d,\"channel\":%u,\"trigger\":%d,\"period_ms\":%u,\"name\":\"",
            (i > 0) ? "," : "", i, (int)cfg.type, cfg.channel, (int)cfg.trigger, cfg.period_ms);
        httpd_resp_send_chunk(req, slot_hdr, strlen(slot_hdr));

        send_json_escaped(req, cfg.name);
        httpd_resp_send_chunk(req, "\",\"script\":\"", 12);
        send_json_escaped(req, cfg.script);
        httpd_resp_send_chunk(req, "\"}", 2);
    }

    httpd_resp_send_chunk(req, "]", 1);

    /* Optionally include raw NVS partition dump when ?nvs=1 is passed */
    char qbuf[16] = {0};
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK &&
        strstr(qbuf, "nvs=1")) {
        const esp_partition_t *nvs_part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
        if (nvs_part) {
            httpd_resp_send_chunk(req, ",\"nvs\":\"", 8);
            uint8_t rbuf[768];
            char b64buf[1024 + 4];
            size_t olen = 0;
            for (size_t off = 0; off < nvs_part->size; off += sizeof(rbuf)) {
                size_t chunk = sizeof(rbuf);
                if (off + chunk > nvs_part->size) chunk = nvs_part->size - off;
                if (esp_partition_read(nvs_part, off, rbuf, chunk) == ESP_OK) {
                    mbedtls_base64_encode((unsigned char *)b64buf, sizeof(b64buf),
                                          &olen, rbuf, chunk);
                    if (olen > 0) httpd_resp_send_chunk(req, b64buf, olen);
                }
            }
            httpd_resp_send_chunk(req, "\"", 1);
        }
    }

    httpd_resp_send_chunk(req, "}", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* /api/restore — import JSON backup (WiFi + scripts) using cJSON */
static esp_err_t api_restore_post(httpd_req_t *req)
{
    int content_len = req->content_len;
    if (content_len <= 0 || content_len > 128 * 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large or empty");
        return ESP_FAIL;
    }
    /* Stream the request body. The NVS base64 blob (up to ~85 KB) is decoded
     * as it arrives into the fs_0 staging area, so we never hold the whole body
     * in RAM, and the live nvs partition is not touched while Matter/OpenThread
     * and the script engine hold NVS handles (deinit under them crashes). The
     * staged image is applied at the next boot (settings_nvs_restore_at_boot). Only
     * the small header JSON (ota + scripts) is buffered for cJSON; /api/backup
     * emits "nvs" last, so the buffered header stays small. */
    static const char MARKER[] = "\"nvs\":\"";
    const size_t MARKER_LEN = sizeof(MARKER) - 1;

    size_t hdr_cap = 4096, hdr_len = 0;
    char *hdr = (char *)malloc(hdr_cap);
    if (!hdr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }

    enum { PH_HEADER, PH_NVS, PH_TAIL } phase = PH_HEADER;
    size_t nvs_dst = 0;
    bool nvs_active = false, nvs_ok = true, failed = false;
    /* httpd runs handlers on a single task, so these can live off the 8 KB
     * handler stack. b64buf is a multiple of 4 so base64 chunks stay aligned. */
    static char b64buf[1024];
    static uint8_t dec[768];
    static char rbuf[1024];
    size_t b64n = 0;

    int received = 0;

    while (received < content_len && !failed) {
        int n = httpd_req_recv(req, rbuf, sizeof(rbuf));
        if (n <= 0) { failed = true; break; }
        received += n;

        for (int i = 0; i < n && !failed; i++) {
            char c = rbuf[i];

            if (phase == PH_HEADER || phase == PH_TAIL) {
                if (hdr_len + 1 >= hdr_cap) {
                    char *nh = (char *)realloc(hdr, hdr_cap * 2);
                    if (!nh) { failed = true; break; }
                    hdr = nh; hdr_cap *= 2;
                }
                hdr[hdr_len++] = c;

                if (phase == PH_HEADER && hdr_len >= MARKER_LEN &&
                    memcmp(hdr + hdr_len - MARKER_LEN, MARKER, MARKER_LEN) == 0) {
                    hdr_len -= MARKER_LEN;                              /* drop marker */
                    if (hdr_len > 0 && hdr[hdr_len - 1] == ',') hdr_len--; /* drop separator */
                    esp_err_t serr = settings_nvs_restore_stage_begin();
                    if (serr == ESP_OK) {
                        nvs_active = true;
                    } else {
                        ESP_LOGE(TAG, "restore: cannot stage NVS image: %s",
                                 esp_err_to_name(serr));
                        nvs_ok = false;
                    }
                    phase = PH_NVS;
                }
            } else { /* PH_NVS: base64 value, decode straight to flash */
                if (c == '"') {
                    if (nvs_active && b64n > 0) {
                        size_t olen = 0;
                        if (mbedtls_base64_decode(dec, sizeof(dec), &olen,
                                (const unsigned char *)b64buf, b64n) == 0 &&
                            olen > 0 &&
                            settings_nvs_restore_stage_write(dec, olen) == ESP_OK) {
                            nvs_dst += olen;
                        } else {
                            nvs_ok = false;
                        }
                    }
                    b64n = 0;
                    phase = PH_TAIL;
                } else {
                    b64buf[b64n++] = c;
                    if (b64n == sizeof(b64buf)) {
                        if (nvs_active) {
                            size_t olen = 0;
                            if (mbedtls_base64_decode(dec, sizeof(dec), &olen,
                                    (const unsigned char *)b64buf, b64n) == 0 &&
                                olen > 0 &&
                                settings_nvs_restore_stage_write(dec, olen) == ESP_OK) {
                                nvs_dst += olen;
                            } else {
                                nvs_ok = false;
                            }
                        }
                        b64n = 0;
                    }
                }
            }
        }
    }

    bool nvs_staged = false;
    if (nvs_active && !failed && nvs_ok && nvs_dst > 0) {
        nvs_staged = (settings_nvs_restore_stage_commit() == ESP_OK);
    } else if (nvs_active) {
        ESP_LOGW(TAG, "restore: NVS image discarded after %u bytes (%s)",
                 (unsigned)nvs_dst, failed ? "recv failed" : "decode error");
    }

    if (failed) {
        free(hdr);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
        return ESP_FAIL;
    }
    if (nvs_active && !nvs_staged) {
        free(hdr);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "NVS image invalid");
        return ESP_FAIL;
    }

    hdr[hdr_len] = '\0';
    cJSON *root = cJSON_Parse(hdr);
    free(hdr);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }

    /* A staged NVS image already contains WiFi, hostname and scripts; writing
     * them into the live partition now would only be thrown away at boot. */
    /* Version 5 backups keep the settings under "settings", 4 and older
     * under "ota" (WiFi, hostname, SRP only). */
    cJSON *ota = NULL;
    if (!nvs_staged) {
        ota = cJSON_GetObjectItem(root, "settings");
        if (!ota) ota = cJSON_GetObjectItem(root, "ota");
    }
    if (ota) {
        cJSON *j_ssid = cJSON_GetObjectItem(ota, "ssid");
        cJSON *j_pass = cJSON_GetObjectItem(ota, "pass");
        cJSON *j_url  = cJSON_GetObjectItem(ota, "url");
        if (j_ssid && cJSON_IsString(j_ssid) && j_ssid->valuestring[0]) {
            settings_wifi_set(
                j_ssid->valuestring,
                (j_pass && cJSON_IsString(j_pass)) ? j_pass->valuestring : "",
                (j_url  && cJSON_IsString(j_url))  ? j_url->valuestring  : "");
        }

        cJSON *j_srp = cJSON_GetObjectItem(ota, "srp_mode");
        if (j_srp && cJSON_IsBool(j_srp)) {
            settings_srp_set(cJSON_IsTrue(j_srp));
        }
        cJSON *j_host = cJSON_GetObjectItem(ota, "hostname");
        if (j_host && cJSON_IsString(j_host) && j_host->valuestring[0]) {
            settings_hostname_set(j_host->valuestring);
        }
        /* "Always on" only on a commissioned device: on a fresh one it would
         * open a WiFi window (and stop BLE pairing) at every boot. */
        cJSON *j = cJSON_GetObjectItem(ota, "wifi_always");
        if (cJSON_IsBool(j) && (!cJSON_IsTrue(j) || matter_is_commissioned()))
            settings_wifi_always_set(cJSON_IsTrue(j));
        j = cJSON_GetObjectItem(ota, "uart_console");
        if (cJSON_IsBool(j)) settings_uart_console_set(cJSON_IsTrue(j));
        j = cJSON_GetObjectItem(ota, "sw_pullup");
        if (cJSON_IsBool(j)) settings_sw_pullup_set(cJSON_IsTrue(j));
        j = cJSON_GetObjectItem(ota, "keepalive_s");
        if (cJSON_IsNumber(j)) settings_keepalive_set((uint32_t)j->valuedouble);
    }

    cJSON *scripts = nvs_staged ? NULL : cJSON_GetObjectItem(root, "scripts");
    if (scripts && cJSON_IsArray(scripts)) {
        cJSON *item;
        cJSON_ArrayForEach(item, scripts) {
            cJSON *j_slot = cJSON_GetObjectItem(item, "slot");
            if (!j_slot || !cJSON_IsNumber(j_slot)) continue;
            int slot = j_slot->valueint;
            if (slot < 0 || slot >= SCRIPT_MAX_SLOTS) continue;

            script_slot_config_t cfg;
            memset(&cfg, 0, sizeof(cfg));

            cJSON *j_type = cJSON_GetObjectItem(item, "type");
            if (j_type && cJSON_IsNumber(j_type))
                cfg.type = (script_slot_type_t)j_type->valueint;
            cJSON *j_ch = cJSON_GetObjectItem(item, "channel");
            if (j_ch && cJSON_IsNumber(j_ch))
                cfg.channel = (uint8_t)j_ch->valueint;
            script_slot_migrate(&cfg.type, &cfg.channel);

            cJSON *j_trig = cJSON_GetObjectItem(item, "trigger");
            if (j_trig && cJSON_IsNumber(j_trig))
                cfg.trigger = (script_trigger_t)j_trig->valueint;

            cJSON *j_period = cJSON_GetObjectItem(item, "period_ms");
            if (j_period && cJSON_IsNumber(j_period))
                cfg.period_ms = (uint16_t)j_period->valueint;

            cJSON *j_name = cJSON_GetObjectItem(item, "name");
            if (j_name && cJSON_IsString(j_name))
                strncpy(cfg.name, j_name->valuestring, SCRIPT_NAME_LEN - 1);

            cJSON *j_script = cJSON_GetObjectItem(item, "script");
            if (j_script && cJSON_IsString(j_script))
                strncpy(cfg.script, j_script->valuestring, SCRIPT_MAX_SIZE - 1);

            if (cfg.type != 0 || cfg.name[0] || cfg.script[0]) {
                script_slot_set((uint8_t)slot, &cfg);
                ESP_LOGI(TAG, "restore: slot %d '%s' type=%d", slot, cfg.name, cfg.type);
            }
        }
    }

    cJSON_Delete(root);
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* /upload — receives raw .bin, writes directly to OTA partition */
static esp_err_t upload_post(httpd_req_t *req)
{
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "No OTA partition found");
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "OTA begin failed");
        return ESP_FAIL;
    }

    char buf[1024];
    int remaining = req->content_len;
    int total     = remaining;
    ESP_LOGI(TAG, "upload start: %d bytes to partition %s",
             total, update_part->label);

    while (remaining > 0) {
        int to_read = (remaining < (int)sizeof(buf)) ? remaining : (int)sizeof(buf);
        int recv = httpd_req_recv(req, buf, to_read);
        if (recv < 0) {
            ESP_LOGE(TAG, "httpd_req_recv error: %d", recv);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Receive failed");
            return ESP_FAIL;
        }
        err = esp_ota_write(ota_handle, buf, recv);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Flash write failed");
            return ESP_FAIL;
        }
        remaining -= recv;
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "OTA verification failed");
        return ESP_FAIL;
    }

    /* Select the freshly written slot. On the ESP-IDF bootloader (new installs)
     * this is just the standard otadata update. Devices still running the stock
     * Shelly OS loader ignore the IDF otadata format and boot the slot recorded
     * in their own SH0S boot-select, so update that instead there. */
    int slot = (int)update_part->subtype - (int)ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    if (shelly_loader_present()) {
        err = shelly_boot_switch_slot(slot);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SH0S boot-select failed: %s", esp_err_to_name(err));
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Setting boot partition failed");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "Shelly boot-select switched to %s (app_%d)",
                 update_part->label, slot);
    } else {
        err = esp_ota_set_boot_partition(update_part);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Setting boot partition failed");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "boot partition set to %s (app_%d)", update_part->label, slot);
    }

    ESP_LOGI(TAG, "upload succeeded (%d bytes), rebooting", total);
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

static esp_err_t url_decode(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '+') { *w++ = ' '; r++; }
        else if (*r == '%' && r[1] && r[2]) {
            char h[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(h, NULL, 16); r += 3;
        } else *w++ = *r++;
    }
    *w = 0; return ESP_OK;
}

static bool form_field(const char *body, const char *key, char *out, size_t outlen)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "%s=", key);
    const char *p = strstr(body, needle);
    if (!p) return false;
    p += strlen(needle);
    const char *e = strchr(p, '&');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    if (n >= outlen) n = outlen - 1;
    memcpy(out, p, n); out[n] = 0;
    url_decode(out);
    return true;
}

static esp_err_t ota_post(httpd_req_t *req)
{
    char body[512] = { 0 };
    int len = recv_body(req, body, sizeof(body));
    if (len == -2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large");
        return ESP_FAIL;
    }
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no body");
        return ESP_FAIL;
    }
    char ssid[33] = {0}, pass[65] = {0}, url[256] = {0};
    char hostname[32] = {0};
    form_field(body, "ssid", ssid, sizeof(ssid));
    form_field(body, "pass", pass, sizeof(pass));
    form_field(body, "url",  url,  sizeof(url));
    form_field(body, "hostname", hostname, sizeof(hostname));
    if (!ssid[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid required");
        return ESP_FAIL;
    }
    settings_wifi_set(ssid, pass, url);
    if (hostname[0]) settings_hostname_set(hostname);
    /* Stored only. The credentials are picked up by the next temporary WiFi
     * window, so wrong ones cost a toggle instead of a reboot; the hostname
     * applies to the DHCP lease of that window. */
    return httpd_resp_sendstr(req, "Saved. Toggle the WiFi window to connect with these settings.");
}

static esp_err_t api_ota_url_post(httpd_req_t *req)
{
    esp_err_t err = ota_update_from_url();
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "No firmware URL saved");
    }
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, esp_err_to_name(err));
    }
    return httpd_resp_sendstr(req, "Fetching firmware, the device reboots when it succeeds");
}

/* ---------- Script API handlers (with Lua syntax validation) ---------- */

static esp_err_t api_script_get(httpd_req_t *req)
{
    char query[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing slot param");
        return ESP_FAIL;
    }
    char val[4] = {0};
    httpd_query_key_value(query, "slot", val, sizeof(val));
    int slot = atoi(val);
    if (slot < 0 || slot >= SCRIPT_MAX_SLOTS) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid slot");
        return ESP_FAIL;
    }

    script_slot_config_t cfg;
    script_slot_get((uint8_t)slot, &cfg);

    /* Worst case every script byte escapes to two, plus the fixed fields. */
    static char json[2 * SCRIPT_MAX_SIZE + 512];
    int pos = 0;
    pos += snprintf(json + pos, sizeof(json) - pos,
        "{\"slot\":%d,\"type\":%d,\"channel\":%u,\"relay_channels\":%d,"
        "\"trigger\":%d,\"period_ms\":%u,\"name\":\"",
        slot, (int)cfg.type, cfg.channel, relay_channel_count(),
        (int)cfg.trigger, cfg.period_ms);

    for (const char *p = cfg.name; *p && pos < (int)sizeof(json) - 10; p++) {
        if (*p == '"' || *p == '\\') json[pos++] = '\\';
        json[pos++] = *p;
    }
    pos += snprintf(json + pos, sizeof(json) - pos, "\",\"script\":\"");

    for (const char *p = cfg.script; *p && pos < (int)sizeof(json) - 10; p++) {
        if (*p == '"' || *p == '\\') { json[pos++] = '\\'; json[pos++] = *p; }
        else if (*p == '\n') { json[pos++] = '\\'; json[pos++] = 'n'; }
        else if (*p == '\r') { json[pos++] = '\\'; json[pos++] = 'r'; }
        else if (*p == '\t') { json[pos++] = '\\'; json[pos++] = 't'; }
        else json[pos++] = *p;
    }
    pos += snprintf(json + pos, sizeof(json) - pos, "\"}");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, pos);
}

/* POST /api/script — save slot config from JSON body (with cJSON + Lua syntax check) */
static esp_err_t api_script_post(httpd_req_t *req)
{
    static char body[2 * SCRIPT_MAX_SIZE + 512];
    int len = recv_body(req, body, sizeof(body));
    if (len == -2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "script too large (max 3999 bytes)");
        return ESP_FAIL;
    }
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid JSON");
        return ESP_FAIL;
    }

    script_slot_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    cJSON *j_slot = cJSON_GetObjectItem(root, "slot");
    int slot = (j_slot && cJSON_IsNumber(j_slot)) ? j_slot->valueint : -1;
    if (slot < 0 || slot >= SCRIPT_MAX_SLOTS) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid slot");
        return ESP_FAIL;
    }

    cJSON *j_type = cJSON_GetObjectItem(root, "type");
    if (j_type && cJSON_IsNumber(j_type))
        cfg.type = (script_slot_type_t)j_type->valueint;
    cJSON *j_ch = cJSON_GetObjectItem(root, "channel");
    if (j_ch && cJSON_IsNumber(j_ch) && j_ch->valueint >= 0)
        cfg.channel = (uint8_t)j_ch->valueint;
    script_slot_migrate(&cfg.type, &cfg.channel);
    if (cfg.type == SLOT_TYPE_RELAY && cfg.channel >= relay_channel_count()) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "this model has no such relay channel");
        return ESP_FAIL;
    }

    cJSON *j_trig = cJSON_GetObjectItem(root, "trigger");
    if (j_trig && cJSON_IsNumber(j_trig))
        cfg.trigger = (script_trigger_t)j_trig->valueint;

    cJSON *j_period = cJSON_GetObjectItem(root, "period_ms");
    if (j_period && cJSON_IsNumber(j_period))
        cfg.period_ms = (uint16_t)j_period->valueint;

    cJSON *j_name = cJSON_GetObjectItem(root, "name");
    if (j_name && cJSON_IsString(j_name))
        strncpy(cfg.name, j_name->valuestring, SCRIPT_NAME_LEN - 1);

    cJSON *j_script = cJSON_GetObjectItem(root, "script");
    if (j_script && cJSON_IsString(j_script)) {
        if (strlen(j_script->valuestring) >= SCRIPT_MAX_SIZE) {
            cJSON_Delete(root);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "script too large (max 3999 bytes)");
            return ESP_FAIL;
        }
        strncpy(cfg.script, j_script->valuestring, SCRIPT_MAX_SIZE - 1);
    }

    cJSON_Delete(root);

    /* Lua syntax validation: try to compile without executing */
    if (cfg.script[0]) {
        lua_State *L = luaL_newstate();
        if (L) {
            int err = luaL_loadstring(L, cfg.script);
            if (err != LUA_OK) {
                const char *msg = lua_tostring(L, -1);
                static char errbuf[256];
                snprintf(errbuf, sizeof(errbuf), "Lua syntax error: %s",
                         msg ? msg : "unknown");
                lua_close(L);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, errbuf);
                return ESP_FAIL;
            }
            lua_close(L);
        }
    }

    esp_err_t err = script_slot_set((uint8_t)slot, &cfg);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t api_script_delete(httpd_req_t *req)
{
    char query[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing slot param");
        return ESP_FAIL;
    }
    char val[4] = {0};
    httpd_query_key_value(query, "slot", val, sizeof(val));
    int slot = atoi(val);
    if (slot < 0 || slot >= SCRIPT_MAX_SLOTS) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid slot");
        return ESP_FAIL;
    }

    script_slot_clear((uint8_t)slot);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

/* GET /api/diag — diagnostics: NVS usage of the "nvs" partition, the
 * commissioned fabrics and the CHIP binding table as the firmware actually
 * holds them. Used to tell whether a binding write persisted, which fabrics
 * still hold the device, and whether the nvs partition is out of space. */
static esp_err_t api_diag_get(httpd_req_t *req)
{
    static char out[3072];
    int pos = 0;

    nvs_stats_t st;
    esp_err_t r = nvs_get_stats(NULL, &st);
    if (r == ESP_OK) {
        pos += snprintf(out + pos, sizeof(out) - pos,
            "NVS (nvs partition):\n"
            "  used_entries  = %d\n"
            "  free_entries  = %d\n"
            "  total_entries = %d\n"
            "  namespaces    = %d\n\n",
            (int) st.used_entries, (int) st.free_entries,
            (int) st.total_entries, (int) st.namespace_count);
    } else {
        pos += snprintf(out + pos, sizeof(out) - pos,
            "NVS stats unavailable: %s\n\n", esp_err_to_name(r));
    }

    /* Enumerate NVS namespaces + per-namespace entry counts. Reveals leftover
     * namespaces on modules upgraded without a factory reset. */
    pos += snprintf(out + pos, sizeof(out) - pos, "Namespaces:\n");
    {
        char names[24][16];
        int  counts[24];
        int  ns = 0;
        nvs_iterator_t it = NULL;
        esp_err_t ir = nvs_entry_find(NVS_DEFAULT_PART_NAME, NULL, NVS_TYPE_ANY, &it);
        while (ir == ESP_OK && it != NULL) {
            nvs_entry_info_t info;
            nvs_entry_info(it, &info);
            int idx = -1;
            for (int i = 0; i < ns; i++) {
                if (strncmp(names[i], info.namespace_name, sizeof(names[0])) == 0) { idx = i; break; }
            }
            if (idx < 0 && ns < 24) {
                idx = ns++;
                strncpy(names[idx], info.namespace_name, sizeof(names[0]) - 1);
                names[idx][sizeof(names[0]) - 1] = '\0';
                counts[idx] = 0;
            }
            if (idx >= 0) counts[idx]++;
            ir = nvs_entry_next(&it);
        }
        nvs_release_iterator(it);
        for (int i = 0; i < ns; i++) {
            pos += snprintf(out + pos, sizeof(out) - pos,
                "  %-16s %d entries\n", names[i], counts[i]);
        }
        pos += snprintf(out + pos, sizeof(out) - pos, "\n");
    }

    char bind[1024];
    int n = matter_fabric_dump(bind, sizeof(bind));
    pos += snprintf(out + pos, sizeof(out) - pos,
        "Fabrics (%d):\n%s\n\n", n, (n > 0 ? bind : "  <none - uncommissioned>"));

    n = matter_binding_dump(bind, sizeof(bind));
    pos += snprintf(out + pos, sizeof(out) - pos,
        "Binding table (%d entr%s):\n%s\n",
        n, (n == 1 ? "y" : "ies"), (n > 0 ? bind : "  <empty>"));

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

static esp_err_t api_log_get(httpd_req_t *req)
{
    /* Static so the 8 kB copy does not come off the httpd task stack. */
    static char out[8193];
    log_buffer_read(out, sizeof(out));

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

static esp_err_t api_owprobe_get(httpd_req_t *req)
{
    /* Static so the report does not come off the httpd task stack. */
    static char out[768];
    sensors_ow_probe(out, sizeof(out));

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, out);
    return ESP_OK;
}

/* ---------- HTTP server ---------- */

static httpd_handle_t s_srv = NULL;

void web_api_start_httpd(void)
{
    if (s_srv) {
        ESP_LOGI(TAG, "httpd already running, skipping start");
        return;
    }
    httpd_handle_t srv = NULL;
    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.stack_size         = 12288;
    hc.recv_wait_timeout  = 30;
    /* Both radios share one antenna: over Thread the node polls its parent, and
     * during the temporary WiFi window the station sleeps between beacons, so a
     * single send can stall for hundreds of milliseconds. With 10 s the 30 kB
     * dashboard died as "httpd_sock_err: error in send : 11" (EAGAIN) instead of
     * just being slow. */
    hc.send_wait_timeout  = 30;
    /* A browser holds several keep-alive sockets open per tab and the Log and
     * Hardware tabs poll on top of that, so the listener runs out of slots.
     * Without lru_purge_enable the next request is not served until an idle
     * socket hits recv_wait_timeout, which looks like a frozen page; purging
     * the least recently used socket keeps the newest request first in line.
     * lwIP has CONFIG_LWIP_MAX_SOCKETS (10) in total and Matter/Thread need
     * several UDP sockets of that, so the listener stays modest. */
    hc.lru_purge_enable   = true;
    /* Each connection can queue TCP_SND_BUF (2880 bytes) of unacked data on
     * top of the WiFi TX copies and the request scratch buffer; two keep that
     * within the heap left next to Matter and Thread. The dashboard sends one
     * request at a time, and LRU purge recycles the oldest socket. */
    hc.max_open_sockets   = 2;
    hc.max_uri_handlers   = 27;
    ESP_ERROR_CHECK(httpd_start(&srv, &hc));

    httpd_uri_t get_root          = { "/",                  HTTP_GET,    form_get,              NULL };
    httpd_uri_t post_upload       = { "/upload",            HTTP_POST,   upload_post,           NULL };
    httpd_uri_t post_ota          = { "/ota",               HTTP_POST,   ota_post,              NULL };
    httpd_uri_t get_settings      = { "/api/settings",      HTTP_GET,    api_settings_get,      NULL };
    httpd_uri_t get_hardware      = { "/api/hardware",      HTTP_GET,    api_hardware_get,      NULL };
    httpd_uri_t post_uart_console = { "/api/uart-console",  HTTP_POST,   api_uart_console_post, NULL };
    httpd_uri_t post_sw_pullup    = { "/api/sw-pullup",     HTTP_POST,   api_sw_pullup_post,    NULL };
    httpd_uri_t post_srp          = { "/api/srp-mode",     HTTP_POST,   api_srp_mode_post,     NULL };
    httpd_uri_t get_hw_config     = { "/api/hw-config",     HTTP_GET,    api_hw_config_get,     NULL };
    httpd_uri_t post_hw_config    = { "/api/hw-config",     HTTP_POST,   api_hw_config_post,    NULL };
    httpd_uri_t post_restart      = { "/api/restart",       HTTP_POST,   api_restart_post,      NULL };
    httpd_uri_t post_wifi_coex    = { "/api/wifi-coex",     HTTP_POST,   api_wifi_coex_post,    NULL };
    httpd_uri_t post_factory      = { "/api/factory-reset", HTTP_POST,   api_factory_reset_post,NULL };
    httpd_uri_t post_commission   = { "/api/commission",    HTTP_POST,   api_commission_post,   NULL };
    httpd_uri_t get_backup        = { "/api/backup",        HTTP_GET,    api_backup_get,        NULL };
    httpd_uri_t post_restore      = { "/api/restore",       HTTP_POST,   api_restore_post,      NULL };
    httpd_uri_t get_script        = { "/api/script",        HTTP_GET,    api_script_get,        NULL };
    httpd_uri_t post_script       = { "/api/script",        HTTP_POST,   api_script_post,       NULL };
    httpd_uri_t del_script        = { "/api/script",        HTTP_DELETE, api_script_delete,     NULL };
    httpd_uri_t get_diag          = { "/api/diag",          HTTP_GET,    api_diag_get,          NULL };
    httpd_uri_t post_restore_stock= { "/api/restore-stock", HTTP_POST,   stock_restore_handle_upload, NULL };
    httpd_uri_t get_stock_fw      = { "/api/stock-fw",      HTTP_GET,    stock_fw_info_get,     NULL };
    httpd_uri_t get_log           = { "/api/log",           HTTP_GET,    api_log_get,           NULL };
    httpd_uri_t get_owprobe       = { "/api/owprobe",       HTTP_GET,    api_owprobe_get,       NULL };
    httpd_uri_t post_keepalive    = { "/api/keepalive",     HTTP_POST,   api_keepalive_post,    NULL };
    httpd_uri_t post_ota_url      = { "/api/ota-url",       HTTP_POST,   api_ota_url_post,      NULL };

    httpd_register_uri_handler(srv, &get_root);
    httpd_register_uri_handler(srv, &post_upload);
    httpd_register_uri_handler(srv, &post_ota);
    httpd_register_uri_handler(srv, &get_settings);
    httpd_register_uri_handler(srv, &get_hardware);
    httpd_register_uri_handler(srv, &post_uart_console);
    httpd_register_uri_handler(srv, &post_sw_pullup);
    httpd_register_uri_handler(srv, &post_srp);
    httpd_register_uri_handler(srv, &get_hw_config);
    httpd_register_uri_handler(srv, &post_hw_config);
    httpd_register_uri_handler(srv, &post_restart);
    httpd_register_uri_handler(srv, &post_wifi_coex);
    httpd_register_uri_handler(srv, &post_factory);
    httpd_register_uri_handler(srv, &post_commission);
    httpd_register_uri_handler(srv, &get_backup);
    httpd_register_uri_handler(srv, &post_restore);
    httpd_register_uri_handler(srv, &get_script);
    httpd_register_uri_handler(srv, &post_script);
    httpd_register_uri_handler(srv, &del_script);
    httpd_register_uri_handler(srv, &get_diag);
    httpd_register_uri_handler(srv, &post_restore_stock);
    httpd_register_uri_handler(srv, &get_stock_fw);
    httpd_register_uri_handler(srv, &get_log);
    httpd_register_uri_handler(srv, &get_owprobe);
    httpd_register_uri_handler(srv, &post_keepalive);
    httpd_register_uri_handler(srv, &post_ota_url);

    s_srv = srv;
}

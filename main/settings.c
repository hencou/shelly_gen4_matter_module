/*
 * Device settings: the one NVS layer for WiFi credentials, hostname, SRP
 * fallback, WiFi mode, binding keepalive and the UART-console / SW-input
 * options, plus the factory reset and the deferred NVS restore.
 *
 * Firmware up to 1.7.4 kept these in the "ota" namespace next to the old bench
 * mode flag; settings_migrate() moves them once into "settings".
 */

#include "settings.h"
#include "matter_device.h"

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

static const char *TAG = "settings";

#define NVS_NS              "settings"
#define NVS_NS_LEGACY       "ota"
#define NVS_KEY_SSID        "ssid"
#define NVS_KEY_PASS        "pass"
#define NVS_KEY_URL         "url"
#define NVS_KEY_SRP         "srp"
#define NVS_KEY_WIFI_ALWAYS "wifi_always"
#define NVS_KEY_HOSTNAME    "hostname"
#define NVS_KEY_KEEPALIVE   "ka_s"
#define NVS_KEY_UART_CON    "uart_con"
#define NVS_KEY_SW_PULLUP   "sw_pullup"
#define NVS_KEY_FACTORY_RST "factory_rst"
#define NVS_KEY_LEGACY_BENCH "bench"

static bool s_srp_mode;
static bool s_uart_console;
static bool s_sw_pullup;
static char s_hostname[32];

/* ---------- NVS helpers ---------- */

static esp_err_t nvs_set_str_safe(nvs_handle_t h, const char *k, const char *v)
{
    return nvs_set_str(h, k, v ? v : "");
}

static bool nvs_load_str(nvs_handle_t h, const char *k, char *buf, size_t buflen)
{
    size_t l = buflen;
    if (nvs_get_str(h, k, buf, &l) != ESP_OK) return false;
    return strlen(buf) > 0;
}

static esp_err_t set_u8(const char *key, uint8_t v)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, key, v);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static uint8_t get_u8(const char *key, uint8_t def)
{
    nvs_handle_t h;
    uint8_t v = def;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, key, &v);
        nvs_close(h);
    }
    return v;
}

/* ---------- Migration from the 1.7.4 "ota" namespace ---------- */

/* Return false only when a stored value could not be written. A copied key
 * is erased from the old namespace, so a retry after a partial failure does
 * not overwrite it again, while a value written there later (by older
 * firmware after a downgrade) still wins. */
static bool copy_str(nvs_handle_t from, nvs_handle_t to, const char *key)
{
    char buf[256];
    size_t l = sizeof(buf);
    if (nvs_get_str(from, key, buf, &l) != ESP_OK) return true;
    if (nvs_set_str(to, key, buf) != ESP_OK) return false;
    nvs_erase_key(from, key);
    return true;
}

static bool copy_u8(nvs_handle_t from, nvs_handle_t to, const char *key)
{
    uint8_t v;
    if (nvs_get_u8(from, key, &v) != ESP_OK) return true;
    if (nvs_set_u8(to, key, v) != ESP_OK) return false;
    nvs_erase_key(from, key);
    return true;
}

void settings_migrate(void)
{
    nvs_handle_t old;
    if (nvs_open(NVS_NS_LEGACY, NVS_READWRITE, &old) != ESP_OK) return;
    nvs_iterator_t it = NULL;
    bool any = nvs_entry_find(NVS_DEFAULT_PART_NAME, NVS_NS_LEGACY, NVS_TYPE_ANY, &it) == ESP_OK;
    nvs_release_iterator(it);
    if (!any) {
        nvs_close(old);
        return;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        nvs_close(old);
        return;
    }
    bool ok = copy_str(old, h, NVS_KEY_SSID);
    ok &= copy_str(old, h, NVS_KEY_PASS);
    ok &= copy_str(old, h, NVS_KEY_URL);
    ok &= copy_str(old, h, NVS_KEY_HOSTNAME);
    ok &= copy_u8(old, h, NVS_KEY_SRP);
    ok &= copy_u8(old, h, NVS_KEY_WIFI_ALWAYS);
    ok &= copy_u8(old, h, NVS_KEY_FACTORY_RST);
    uint32_t ka;
    if (nvs_get_u32(old, NVS_KEY_KEEPALIVE, &ka) == ESP_OK) {
        if (nvs_set_u32(h, NVS_KEY_KEEPALIVE, ka) == ESP_OK) nvs_erase_key(old, NVS_KEY_KEEPALIVE);
        else ok = false;
    }
    /* Bench mode did two things; keep both so a bench unit behaves the same. */
    uint8_t bench = 0;
    if (nvs_get_u8(old, NVS_KEY_LEGACY_BENCH, &bench) == ESP_OK) {
        uint8_t on = bench ? 1 : 0;
        if (nvs_set_u8(h, NVS_KEY_UART_CON, on) == ESP_OK &&
            nvs_set_u8(h, NVS_KEY_SW_PULLUP, on) == ESP_OK)
            nvs_erase_key(old, NVS_KEY_LEGACY_BENCH);
        else
            ok = false;
    }
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    /* Keep the old namespace until every value is copied; the next boot retries. */
    if (!ok || err != ESP_OK) {
        ESP_LOGE(TAG, "moving settings from the \"ota\" namespace failed, kept for a retry");
    } else {
        nvs_erase_all(old);
        nvs_commit(old);
        ESP_LOGW(TAG, "settings moved from the \"ota\" namespace (bench mode %d)", bench);
    }
    nvs_close(old);
}

/* ---------- Cached values ---------- */

static void hostname_build_default(char *buf, size_t len)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(buf, len, "shelly-%02X%02X%02X", mac[3], mac[4], mac[5]);
}

void settings_load(void)
{
    s_srp_mode     = get_u8(NVS_KEY_SRP, 0) != 0;
    s_uart_console = get_u8(NVS_KEY_UART_CON, 0) != 0;
    s_sw_pullup    = get_u8(NVS_KEY_SW_PULLUP, 0) != 0;

    s_hostname[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_load_str(h, NVS_KEY_HOSTNAME, s_hostname, sizeof(s_hostname));
        nvs_close(h);
    }
    if (!s_hostname[0]) hostname_build_default(s_hostname, sizeof(s_hostname));

    ESP_LOGI(TAG, "hostname=%s srp=%d uart_console=%d sw_pullup=%d",
             s_hostname, s_srp_mode, s_uart_console, s_sw_pullup);
}

/* ---------- WiFi credentials ---------- */

esp_err_t settings_wifi_set(const char *ssid, const char *pass, const char *url)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str_safe(h, NVS_KEY_SSID, ssid);
    nvs_set_str_safe(h, NVS_KEY_PASS, pass);
    nvs_set_str_safe(h, NVS_KEY_URL,  url);
    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "credentials saved (ssid=%s, url=%s)",
             ssid ? ssid : "?", url ? url : "?");
    return err;
}

bool settings_wifi_get(char *ssid, size_t ssidlen,
                       char *pass, size_t passlen,
                       char *url,  size_t urllen)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = nvs_load_str(h, NVS_KEY_SSID, ssid, ssidlen);
    if (ok) {
        nvs_load_str(h, NVS_KEY_PASS, pass, passlen);
        nvs_load_str(h, NVS_KEY_URL,  url,  urllen);
    }
    nvs_close(h);
    return ok;
}

/* ---------- Flags ---------- */

bool settings_srp_get(void) { return s_srp_mode; }

esp_err_t settings_srp_set(bool on)
{
    esp_err_t err = set_u8(NVS_KEY_SRP, on);
    if (err == ESP_OK) s_srp_mode = on;
    return err;
}

bool settings_uart_console_get(void) { return s_uart_console; }

esp_err_t settings_uart_console_set(bool on)
{
    esp_err_t err = set_u8(NVS_KEY_UART_CON, on);
    if (err == ESP_OK) s_uart_console = on;
    return err;
}

bool settings_sw_pullup_get(void) { return s_sw_pullup; }

esp_err_t settings_sw_pullup_set(bool on)
{
    esp_err_t err = set_u8(NVS_KEY_SW_PULLUP, on);
    if (err == ESP_OK) s_sw_pullup = on;
    return err;
}

bool settings_wifi_always_get(void) { return get_u8(NVS_KEY_WIFI_ALWAYS, 0) != 0; }

esp_err_t settings_wifi_always_set(bool on) { return set_u8(NVS_KEY_WIFI_ALWAYS, on); }

bool settings_keepalive_get(uint32_t *seconds)
{
    nvs_handle_t h;
    bool ok = false;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_u32(h, NVS_KEY_KEEPALIVE, seconds) == ESP_OK;
        nvs_close(h);
    }
    return ok;
}

esp_err_t settings_keepalive_set(uint32_t seconds)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u32(h, NVS_KEY_KEEPALIVE, seconds);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* ---------- Hostname ---------- */

const char *settings_hostname_get(void) { return s_hostname; }

esp_err_t settings_hostname_set(const char *name)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str_safe(h, NVS_KEY_HOSTNAME, name);
    err = nvs_commit(h);
    nvs_close(h);
    strncpy(s_hostname, name, sizeof(s_hostname) - 1);
    s_hostname[sizeof(s_hostname) - 1] = '\0';
    ESP_LOGI(TAG, "hostname saved: %s", s_hostname);
    return err;
}

/* ---------- Factory reset ---------- */

esp_err_t settings_factory_reset_request(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, NVS_KEY_FACTORY_RST, 1);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void settings_factory_reset_and_reboot(const char *reason)
{
    esp_err_t err = settings_factory_reset_request();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory reset (%s): cannot set flag: %s", reason, esp_err_to_name(err));
        return;
    }
    ESP_LOGW(TAG, "Factory reset (%s): nvs is wiped at the next boot", reason);
    /* Hand the SRP name back first: the wipe takes the client key with it, and
     * the server would otherwise refuse the same host name under the new key. */
    matter_srp_deregister(3000);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

void settings_factory_reset_at_boot(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, NVS_KEY_FACTORY_RST, &v);
        nvs_close(h);
    }
    if (!v) return;
    ESP_LOGW(TAG, "factory reset pending: wiping nvs before Matter/Thread start");
    nvs_flash_deinit();
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
}

/* NVS restore staging. fs_0 is a stock placeholder this firmware never uses
 * (return-to-stock overwrites it anyway). Sector 0 holds the header, written
 * last so a half-uploaded image is never applied; the image starts at 0x1000. */
#define NVS_STAGE_PART     "fs_0"
#define NVS_STAGE_MAGIC    0x4E565352u /* "NVSR" */
#define NVS_STAGE_DATA_OFF 0x1000

typedef struct {
    uint32_t magic;
    uint32_t len;
    uint32_t crc;
} nvs_stage_hdr_t;

static const esp_partition_t *s_stage_part = NULL;
static size_t   s_stage_len = 0;
static uint32_t s_stage_crc = 0;

static const esp_partition_t *nvs_stage_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY,
                                    NVS_STAGE_PART);
}

static const esp_partition_t *nvs_live_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
}

esp_err_t settings_nvs_restore_stage_begin(void)
{
    const esp_partition_t *nvs = nvs_live_partition();
    s_stage_part = nvs_stage_partition();
    if (!s_stage_part || !nvs) return ESP_ERR_NOT_FOUND;
    if (s_stage_part->size < NVS_STAGE_DATA_OFF + nvs->size) return ESP_ERR_INVALID_SIZE;
    s_stage_len = 0;
    s_stage_crc = 0;
    return esp_partition_erase_range(s_stage_part, 0, NVS_STAGE_DATA_OFF + nvs->size);
}

esp_err_t settings_nvs_restore_stage_write(const void *data, size_t len)
{
    const esp_partition_t *nvs = nvs_live_partition();
    if (!s_stage_part || !nvs) return ESP_ERR_INVALID_STATE;
    if (s_stage_len + len > nvs->size) return ESP_ERR_INVALID_SIZE;
    esp_err_t err = esp_partition_write(s_stage_part, NVS_STAGE_DATA_OFF + s_stage_len,
                                        data, len);
    if (err != ESP_OK) return err;
    s_stage_crc = esp_rom_crc32_le(s_stage_crc, (const uint8_t *)data, len);
    s_stage_len += len;
    return ESP_OK;
}

esp_err_t settings_nvs_restore_stage_commit(void)
{
    if (!s_stage_part || s_stage_len == 0) return ESP_ERR_INVALID_STATE;
    nvs_stage_hdr_t hdr = { NVS_STAGE_MAGIC, (uint32_t)s_stage_len, s_stage_crc };
    esp_err_t err = esp_partition_write(s_stage_part, 0, &hdr, sizeof(hdr));
    s_stage_part = NULL;
    if (err == ESP_OK)
        ESP_LOGW(TAG, "restore: %u-byte NVS image staged, applied at the next boot",
                 (unsigned)s_stage_len);
    return err;
}

void settings_nvs_restore_at_boot(void)
{
    const esp_partition_t *stage = nvs_stage_partition();
    const esp_partition_t *nvs   = nvs_live_partition();
    if (!stage || !nvs) return;

    nvs_stage_hdr_t hdr;
    if (esp_partition_read(stage, 0, &hdr, sizeof(hdr)) != ESP_OK) return;
    if (hdr.magic != NVS_STAGE_MAGIC) return;

    if (hdr.len == 0 || hdr.len > nvs->size) {
        ESP_LOGE(TAG, "restore: staged NVS image has bad length %" PRIu32 " — discarded",
                 hdr.len);
        esp_partition_erase_range(stage, 0, NVS_STAGE_DATA_OFF);
        return;
    }

    /* Verify the staged image first: the live nvs is only erased once we know
     * the replacement is intact. */
    static uint8_t buf[4096];
    uint32_t crc = 0;
    esp_err_t err = ESP_OK;
    for (uint32_t off = 0; err == ESP_OK && off < hdr.len; off += sizeof(buf)) {
        size_t n = hdr.len - off < sizeof(buf) ? hdr.len - off : sizeof(buf);
        err = esp_partition_read(stage, NVS_STAGE_DATA_OFF + off, buf, n);
        if (err == ESP_OK) crc = esp_rom_crc32_le(crc, buf, n);
    }
    if (err != ESP_OK || crc != hdr.crc) {
        ESP_LOGE(TAG, "restore: staged NVS image unreadable or CRC mismatch — "
                      "discarded, current nvs kept");
        esp_partition_erase_range(stage, 0, NVS_STAGE_DATA_OFF);
        return;
    }

    ESP_LOGW(TAG, "restore: applying staged NVS image (%" PRIu32 " bytes) before "
                  "Matter/Thread start", hdr.len);
    nvs_flash_deinit();

    err = esp_partition_erase_range(nvs, 0, nvs->size);
    for (uint32_t off = 0; err == ESP_OK && off < hdr.len; off += sizeof(buf)) {
        size_t n = hdr.len - off < sizeof(buf) ? hdr.len - off : sizeof(buf);
        err = esp_partition_read(stage, NVS_STAGE_DATA_OFF + off, buf, n);
        if (err == ESP_OK) err = esp_partition_write(nvs, off, buf, n);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "restore: applying NVS image failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "restore: NVS image applied");
    }

    esp_partition_erase_range(stage, 0, NVS_STAGE_DATA_OFF);
    err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

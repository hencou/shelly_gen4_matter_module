/*
 * Stock-firmware lookup — see stock_fw.h.
 */

#include "stock_fw.h"

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "hw_config.h"
#include "esp_http_client.h"
#include "cJSON.h"

static const char *TAG = "stock_fw";

/* The factory JSON lives at offset 0 of the `shelly` partition. It carries the
 * Matter credentials too, so only read the small head we need for the model. */
#define SHELLY_HEAD_LEN 3072

/* Factory model (device label) -> Shelly update app code and hardware profile.
 * The standard-size model strings come from the per-model pin tables inside the
 * stock images; the Mini, Plug, 1L and 2L strings are the model IDs Shelly
 * reports in Shelly.GetDeviceInfo. Every app code below is confirmed to resolve
 * on updates.shelly.cloud. */
static const struct {
    const char *model;
    const char *app;
    hw_device_type_t type;
} MODEL_APP[] = {
    { "S4SW-001X16EU",   "S1G4",      HW_1_GEN4        },   /* Shelly 1 Gen4 */
    { "S4SW-001X15UL",   "S1G4",      HW_1_GEN4        },   /* Shelly 1 Gen4 UL */
    { "S4SW-001X8EU",    "Mini1G4",   HW_1_MINI_GEN4   },   /* Shelly 1 Mini Gen4 */
    { "S4SW-001P16EU",   "S1PMG4",    HW_1PM_GEN4      },   /* Shelly 1PM Gen4 */
    { "S4SW-001P8EU",    "Mini1PMG4", HW_1PM_MINI_GEN4 },   /* Shelly 1PM Mini Gen4 */
    { "S4SW-002P16EU",   "S2PMG4",    HW_2PM_GEN4      },   /* Shelly 2PM Gen4 */
    { "S4SN-0A24X",      "I4G4",      HW_I4_GEN4       },   /* Shelly i4 Gen4 */
    { "S4SN-0D24X",      "I4G4",      HW_I4_GEN4       },   /* Shelly i4 DC Gen4 */
    { "S4SN-2A24X",      "I4G4",      HW_I4_GEN4       },   /* Shelly i4 Mini Gen4 */
    { "S4SW-0A1X1EUL",   "S1LG4",     HW_1L_GEN4       },   /* Shelly 1L Gen4 */
    { "S4SW-0A2X4EUL",   "S2LG4",     HW_2L_GEN4       },   /* Shelly 2L Gen4 */
    { "S4EM-001PXCEU16", "MiniEMG4",  HW_EM_MINI_GEN4  },   /* Shelly EM Mini Gen4 */
    { "S4PL-00116US",    "PlugUSG4",  HW_PLUG_US_GEN4  },   /* Shelly Plug US Gen4 */
    { "S4PL-00416EU",    "PowerStrip", HW_POWER_STRIP_GEN4 }, /* Shelly Power Strip 4 Gen4 (EU) */
    { "S4PL-00415US",    "PowerStrip", HW_POWER_STRIP_GEN4 }, /* Shelly Power Strip 4 Gen4 (US) */
};

/* Fallback when the factory model is unknown: the app code for the device type
 * selected on the management page. Matter firmware only — the Zigbee variants
 * ("...ZB") are a different build for the same hardware and must never be
 * flashed onto a Matter module. */
static const char *APP_FOR_HW_TYPE[HW_TYPE_COUNT] = {
    [HW_1_GEN4]      = "S1G4",
    [HW_1_MINI_GEN4] = "Mini1G4",
    [HW_1PM_GEN4]    = "S1PMG4",
    [HW_2PM_GEN4]    = "S2PMG4",
    [HW_I4_GEN4]     = "I4G4",
    [HW_1L_GEN4]     = "S1LG4",
    [HW_2L_GEN4]     = "S2LG4",
    [HW_1PM_MINI_GEN4] = "Mini1PMG4",
    [HW_EM_MINI_GEN4]  = "MiniEMG4",
    [HW_PLUG_US_GEN4]  = "PlugUSG4",
    [HW_POWER_STRIP_GEN4] = "PowerStrip",
};

const char *stock_fw_app_for_model(const char *model)
{
    if (!model || !model[0]) return NULL;
    for (size_t i = 0; i < sizeof(MODEL_APP) / sizeof(MODEL_APP[0]); i++) {
        if (strcmp(model, MODEL_APP[i].model) == 0) return MODEL_APP[i].app;
    }
    return NULL;
}

bool stock_fw_type_for_model(const char *model, hw_device_type_t *out)
{
    if (!model || !model[0] || !out) return false;
    for (size_t i = 0; i < sizeof(MODEL_APP) / sizeof(MODEL_APP[0]); i++) {
        if (strcmp(model, MODEL_APP[i].model) == 0) {
            *out = MODEL_APP[i].type;
            return true;
        }
    }
    return false;
}

esp_err_t stock_fw_read_model(char *out, size_t len)
{
    if (!out || len == 0) return ESP_ERR_INVALID_ARG;
    out[0] = '\0';

    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "shelly");
    if (!p) {
        ESP_LOGW(TAG, "no `shelly` partition");
        return ESP_ERR_NOT_FOUND;
    }

    char *buf = malloc(SHELLY_HEAD_LEN + 1);
    if (!buf) return ESP_ERR_NO_MEM;

    size_t rd = p->size < SHELLY_HEAD_LEN ? p->size : SHELLY_HEAD_LEN;
    esp_err_t err = esp_partition_read(p, 0, buf, rd);
    if (err != ESP_OK) { free(buf); return err; }
    buf[rd] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return ESP_ERR_INVALID_STATE;

    cJSON *factory = cJSON_GetObjectItem(root, "factory");
    cJSON *model = factory ? cJSON_GetObjectItem(factory, "model") : NULL;
    if (cJSON_IsString(model) && model->valuestring[0]) {
        strncpy(out, model->valuestring, len - 1);
        out[len - 1] = '\0';
        err = ESP_OK;
    } else {
        err = ESP_ERR_NOT_FOUND;
    }
    cJSON_Delete(root);
    return err;
}

/* Fetch the update-lookup JSON for an app code into a caller buffer. */
static esp_err_t fetch_lookup(const char *app, char *body, size_t body_len, int *out_status)
{
    char url[128];
    snprintf(url, sizeof(url), "https://updates.shelly.cloud/update/%s", app);

    /* updates.shelly.cloud / fwcdn.shelly.cloud use a private "Allterco" CA that
     * is not in any standard root-certificate bundle, so TLS verification always
     * fails ("No matching trusted root certificate found"). This lookup only
     * returns a version string and a download URL — no code runs from it, and the
     * firmware itself is SHA-256-verified during return-to-stock — so we
     * deliberately skip certificate verification here (no crt_bundle attached =>
     * esp-tls uses MBEDTLS_SSL_VERIFY_NONE). */
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .skip_cert_common_name_check = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_FAIL;

    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(c); return err; }

    esp_http_client_fetch_headers(c);
    int total = 0;
    while (total < (int)body_len - 1) {
        int r = esp_http_client_read(c, body + total, body_len - 1 - total);
        if (r <= 0) break;
        total += r;
    }
    body[total] = '\0';
    *out_status = esp_http_client_get_status_code(c);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return ESP_OK;
}

esp_err_t stock_fw_info_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");

    char model[48] = {0};
    esp_err_t err = stock_fw_read_model(model, sizeof(model));
    if (err != ESP_OK) {
        return httpd_resp_sendstr(req,
            "{\"ok\":false,\"error\":\"could not read model from factory partition\"}");
    }

    const char *app = stock_fw_app_for_model(model);
    if (!app) {
        /* Unknown model: fall back to the selected device type. */
        hw_device_type_t t = hw_profile()->type;
        if ((int)t >= 0 && (int)t < HW_TYPE_COUNT) app = APP_FOR_HW_TYPE[t];
    }
    const char *query = app ? app : model;

    char *body = malloc(2048);
    if (!body) {
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"out of memory\"}");
    }
    int status = 0;
    err = fetch_lookup(query, body, 2048, &status);

    char resp[1024];
    if (err != ESP_OK || status != 200) {
        snprintf(resp, sizeof(resp),
            "{\"ok\":false,\"model\":\"%s\",\"app\":\"%s\",\"error\":"
            "\"lookup failed (device needs internet; enable WiFi). status=%d\"}",
            model, query, status);
        free(body);
        return httpd_resp_sendstr(req, resp);
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return httpd_resp_sendstr(req,
            "{\"ok\":false,\"error\":\"could not parse lookup response\"}");
    }

    cJSON *stable = cJSON_GetObjectItem(root, "stable");
    cJSON *ver = stable ? cJSON_GetObjectItem(stable, "version") : NULL;
    cJSON *url = stable ? cJSON_GetObjectItem(stable, "url") : NULL;
    if (cJSON_IsString(ver) && cJSON_IsString(url)) {
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"model\":\"%s\",\"app\":\"%s\","
            "\"version\":\"%s\",\"url\":\"%s\"}",
            model, query, ver->valuestring, url->valuestring);
    } else {
        snprintf(resp, sizeof(resp),
            "{\"ok\":false,\"model\":\"%s\",\"app\":\"%s\","
            "\"error\":\"no stable build in lookup response\"}",
            model, query);
    }
    cJSON_Delete(root);
    return httpd_resp_sendstr(req, resp);
}

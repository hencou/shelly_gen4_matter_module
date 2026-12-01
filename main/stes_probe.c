/*
 * Read-only STES probe for the Shelly 1L/2L Gen4 (see STES.md).
 *
 * Every 30 s: handshake (0x30) until the STM answers, then read the state of
 * relay 0 and 1 (0x52). All TX and RX bytes are logged as hex so the web log
 * shows the raw protocol. Relay ON/OFF (0x50/0x51), the config commands and
 * the STM bootloader lines (GPIO5 BOOT0, GPIO4 RESET) are deliberately unused.
 */
#include "stes_probe.h"

#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "stes";

#define STES_UART     UART_NUM_1
#define STES_RX_GPIO  10
#define STES_TX_GPIO  1
#define STES_BAUD     115200
#define STES_REPLY_MS 400
#define STES_PERIOD_MS 30000

#define CMD_HANDSHAKE  0x30
#define CMD_READ_RELAY 0x52

static void log_hex(const char *what, const uint8_t *b, int n)
{
    char line[3 * 64 + 1];
    int pos = 0;
    for (int i = 0; i < n && i < 64; i++) {
        pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", b[i]);
    }
    line[pos] = 0;
    ESP_LOGI(TAG, "%s (%d): %s", what, n, line);
}

static void stes_send(uint8_t cmd, const uint8_t *payload, uint8_t plen)
{
    uint8_t f[16];
    uint8_t len = plen + 1;
    uint8_t sum = (uint8_t)(len - 1) + cmd;
    f[0] = 0xAA;
    f[1] = 0x55;
    f[2] = len;
    f[3] = cmd;
    for (uint8_t i = 0; i < plen; i++) {
        f[4 + i] = payload[i];
        sum += payload[i];
    }
    f[4 + plen] = (uint8_t)~sum;
    uart_flush_input(STES_UART);
    uart_write_bytes(STES_UART, (const char *)f, 5 + plen);
    log_hex("TX", f, 5 + plen);
}

/* Collects whatever arrives within the reply window, logs it raw, then
 * decodes the first frame. Returns the reply CMD or -1. */
static int stes_recv(uint8_t *payload, int *plen)
{
    uint8_t b[64];
    int n = uart_read_bytes(STES_UART, b, sizeof(b), pdMS_TO_TICKS(STES_REPLY_MS));
    if (n <= 0) {
        ESP_LOGW(TAG, "RX: no reply within %d ms", STES_REPLY_MS);
        return -1;
    }
    log_hex("RX", b, n);
    for (int i = 0; i + 4 < n; i++) {
        if (b[i] != 0xAA || b[i + 1] != 0x55) continue;
        int len = b[i + 2];
        if (len < 1 || i + 3 + len >= n) {
            ESP_LOGW(TAG, "RX: frame at %d truncated (len %d)", i, len);
            return -1;
        }
        uint8_t sum = (uint8_t)(len - 1);
        for (int k = 0; k < len; k++) sum += b[i + 3 + k];
        uint8_t chk = b[i + 3 + len];
        if ((uint8_t)~sum != chk) {
            ESP_LOGW(TAG, "RX: checksum %02X, expected %02X",
                     chk, (uint8_t)~sum);
        }
        *plen = len - 1;
        memcpy(payload, &b[i + 4], len - 1);
        return b[i + 3];
    }
    ESP_LOGW(TAG, "RX: no AA 55 frame found");
    return -1;
}

static void stes_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    for (;;) {
        uint8_t p[64];
        int plen = 0;
        const uint8_t zero = 0;
        stes_send(CMD_HANDSHAKE, &zero, 1);
        int cmd = stes_recv(p, &plen);
        if (cmd >= 0) {
            ESP_LOGI(TAG, "handshake reply cmd=0x%02X payload_len=%d", cmd, plen);
            for (uint8_t relay = 0; relay < 2; relay++) {
                vTaskDelay(pdMS_TO_TICKS(50));
                stes_send(CMD_READ_RELAY, &relay, 1);
                cmd = stes_recv(p, &plen);
                if (cmd < 0) continue;
                if (plen == 3) {
                    ESP_LOGI(TAG, "relay %u: cmd=0x%02X status=0x%02X relay=%u state=%u",
                             relay, cmd, p[0], p[1], p[2]);
                } else {
                    ESP_LOGI(TAG, "relay %u: cmd=0x%02X payload_len=%d (expected 3)",
                             relay, cmd, plen);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(STES_PERIOD_MS));
    }
}

void stes_probe_start(void)
{
    const uart_config_t cfg = {
        .baud_rate  = STES_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(STES_UART, 256, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install: %s", esp_err_to_name(err));
        return;
    }
    uart_param_config(STES_UART, &cfg);
    uart_set_pin(STES_UART, STES_TX_GPIO, STES_RX_GPIO,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    ESP_LOGI(TAG, "STES probe on UART1 TX=GPIO%d RX=GPIO%d @ %d baud (read-only)",
             STES_TX_GPIO, STES_RX_GPIO, STES_BAUD);
    xTaskCreate(stes_task, "stes_probe", 3072, NULL, 3, NULL);
}

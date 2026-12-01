/*
 * STES driver for the Shelly 1L/2L Gen4 relay STM32 (see STES.md).
 *
 * Frame: AA 55 | LEN | CMD | PAYLOAD (LEN-1) | ~((LEN-1) + CMD + sum(PAYLOAD))
 * The STM replies with CMD | 0x80. Relay replies carry [status, relay, state].
 *
 * One task owns the UART: it handshakes (0x30) until the STM answers, reads the
 * relay states (0x52), sends 0x50 (ON) / 0x51 (OFF) whenever a requested state
 * differs from the state the STM reported, and re-reads the states every 30 s.
 * The STM bootloader lines (GPIO5 BOOT0, GPIO4 RESET) are never touched.
 */
#include "stes.h"

#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "stes";

#define STES_UART      UART_NUM_1
#define STES_RX_GPIO   10
#define STES_TX_GPIO   1
#define STES_BAUD      115200
#define STES_REPLY_MS  400
#define STES_GAP_MS    50
#define STES_POLL_MS   30000
#define STES_MAX_CH    2
#define STES_RETRIES   3

#define CMD_HANDSHAKE  0x30
#define CMD_RELAY_ON   0x50
#define CMD_RELAY_OFF  0x51
#define CMD_READ_RELAY 0x52

#define STATE_UNKNOWN  0xFF

static TaskHandle_t s_task;
static int s_count;
static volatile uint8_t s_target[STES_MAX_CH] = { STATE_UNKNOWN, STATE_UNKNOWN };
static uint8_t s_actual[STES_MAX_CH] = { STATE_UNKNOWN, STATE_UNKNOWN };

static void log_hex(esp_log_level_t lvl, const char *what, const uint8_t *b, int n)
{
    char line[3 * 16 + 1];
    int pos = 0;
    for (int i = 0; i < n && i < 16; i++) {
        pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", b[i]);
    }
    line[pos] = 0;
    ESP_LOG_LEVEL_LOCAL(lvl, TAG, "%s: %s", what, line);
}

static void stes_send(esp_log_level_t lvl, uint8_t cmd, const uint8_t *payload, uint8_t plen)
{
    uint8_t f[13];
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
    log_hex(lvl, "TX", f, 5 + plen);
}

static bool read_byte(uint8_t *b, int64_t deadline_us)
{
    int64_t left = (deadline_us - esp_timer_get_time()) / 1000;
    if (left <= 0) return false;
    return uart_read_bytes(STES_UART, b, 1, pdMS_TO_TICKS(left) + 1) == 1;
}

/* Reads one reply frame. Returns its CMD, or -1 on timeout / bad checksum. */
static int stes_recv(esp_log_level_t lvl, uint8_t *payload, int *plen)
{
    int64_t deadline = esp_timer_get_time() + STES_REPLY_MS * 1000;
    uint8_t f[3 + 255 + 1];
    uint8_t prev = 0, b;
    for (;;) {
        if (!read_byte(&b, deadline)) {
            ESP_LOGW(TAG, "no STM reply within %d ms", STES_REPLY_MS);
            return -1;
        }
        if (prev == 0xAA && b == 0x55) break;
        prev = b;
    }
    f[0] = 0xAA;
    f[1] = 0x55;
    if (!read_byte(&f[2], deadline) || f[2] < 1 || f[2] > 16) {
        ESP_LOGW(TAG, "bad or missing frame length");
        return -1;
    }
    int len = f[2];
    for (int k = 0; k <= len; k++) {
        if (!read_byte(&f[3 + k], deadline)) {
            ESP_LOGW(TAG, "truncated frame");
            return -1;
        }
    }
    log_hex(lvl, "RX", f, 4 + len);
    uint8_t sum = (uint8_t)(len - 1);
    for (int k = 0; k < len; k++) sum += f[3 + k];
    if ((uint8_t)~sum != f[3 + len]) {
        ESP_LOGW(TAG, "checksum error");
        return -1;
    }
    *plen = len - 1;
    memcpy(payload, &f[4], len - 1);
    return f[3];
}

/* Sends a relay command and stores the reported state. */
static bool relay_cmd(uint8_t cmd, uint8_t ch, esp_log_level_t lvl)
{
    uint8_t p[16];
    int plen = 0;
    vTaskDelay(pdMS_TO_TICKS(STES_GAP_MS));
    stes_send(lvl, cmd, &ch, 1);
    int rc = stes_recv(lvl, p, &plen);
    if (rc < 0) return false;
    if (rc != (cmd | 0x80) || plen != 3 || p[1] != ch) {
        ESP_LOGW(TAG, "relay %u: unexpected reply cmd=0x%02X len=%d", ch, rc, plen);
        return false;
    }
    if (p[0] != 0) {
        ESP_LOGW(TAG, "relay %u: status 0x%02X state %u", ch, p[0], p[2]);
        return false;
    }
    if (p[2] != s_actual[ch]) {
        ESP_LOGI(TAG, "relay %u: state %u", ch, p[2]);
    }
    s_actual[ch] = p[2];
    return true;
}

static bool handshake(void)
{
    uint8_t p[16];
    int plen = 0;
    const uint8_t zero = 0;
    stes_send(ESP_LOG_DEBUG, CMD_HANDSHAKE, &zero, 1);
    int rc = stes_recv(ESP_LOG_DEBUG, p, &plen);
    if (rc != (CMD_HANDSHAKE | 0x80) || plen < 3 || p[0] != 0 || p[2] != 1) {
        return false;
    }
    ESP_LOGI(TAG, "STM handshake OK");
    return true;
}

static void stes_task(void *arg)
{
    bool established = false;
    int failures = 0;
    int retries[STES_MAX_CH] = { 0 };
    for (;;) {
        if (!established) {
            if (!handshake()) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            established = true;
            failures = 0;
            for (int ch = 0; ch < s_count; ch++) {
                relay_cmd(CMD_READ_RELAY, ch, ESP_LOG_DEBUG);
            }
        }

        for (int ch = 0; ch < s_count; ch++) {
            uint8_t want = s_target[ch];
            if (want == STATE_UNKNOWN || want == s_actual[ch] || retries[ch] >= STES_RETRIES) {
                continue;
            }
            uint8_t cmd = want ? CMD_RELAY_ON : CMD_RELAY_OFF;
            ESP_LOGI(TAG, "relay %d -> %s", ch, want ? "ON" : "OFF");
            if (!relay_cmd(cmd, ch, ESP_LOG_INFO)) {
                failures++;
            }
            if (s_actual[ch] != want && ++retries[ch] >= STES_RETRIES) {
                ESP_LOGE(TAG, "relay %d did not reach %s, giving up until the next request",
                         ch, want ? "ON" : "OFF");
            }
        }
        if (failures >= STES_RETRIES) {
            ESP_LOGW(TAG, "STM not answering, redoing the handshake");
            established = false;
            continue;
        }

        bool pending = false;
        for (int ch = 0; ch < s_count; ch++) {
            pending |= s_target[ch] != STATE_UNKNOWN && s_target[ch] != s_actual[ch]
                       && retries[ch] < STES_RETRIES;
        }
        if (pending) continue;

        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STES_POLL_MS)) != 0) {
            for (int ch = 0; ch < s_count; ch++) retries[ch] = 0;
            failures = 0;
            continue;
        }
        bool ok = true;
        for (int ch = 0; ch < s_count; ch++) {
            ok &= relay_cmd(CMD_READ_RELAY, ch, ESP_LOG_DEBUG);
        }
        failures = ok ? 0 : failures + 1;
    }
}

void stes_relay_set(int ch, bool on)
{
    if (ch < 0 || ch >= s_count) return;
    s_target[ch] = on ? 1 : 0;
    if (s_task) xTaskNotifyGive(s_task);
}

void stes_init(int relay_count)
{
    s_count = relay_count > STES_MAX_CH ? STES_MAX_CH : relay_count;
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
    ESP_LOGI(TAG, "STES on UART1 TX=GPIO%d RX=GPIO%d @ %d baud, %d relay(s)",
             STES_TX_GPIO, STES_RX_GPIO, STES_BAUD, s_count);
    xTaskCreate(stes_task, "stes", 3072, NULL, 5, &s_task);
}

/*
 * Sensor tasks:
 *   1) DS18B20 via dual-pin 1-Wire (ADDON_ONEWIRE_TX_GPIO + ADDON_ONEWIRE_RX_GPIO):
 *      The Shelly Plus Add-on uses an ISO7221A galvanic isolator that
 *      splits the bidirectional 1-Wire protocol into separate TX (output) and
 *      RX (input) lines. TX = GPIO9 (data out), RX = GPIO16 (data in).
 *      Every TEMP_REPORT_INT_S seconds a conversion + ReadScratchpad.
 *      Reports centi-degrees Celsius (ZCL Temperature Measurement format).
 *   2) Analog IN / occupancy (ADDON_ANALOG_GPIO):
 *      The Add-on encodes the 0–10 V analog input as a PWM duty cycle.
 *      occ_task measures the duty cycle by rapid-sampling over a 100 ms
 *      window and thresholds at 50 % to derive occupied / clear.
 */

#include "sensors.h"
#include "app_config.h"
#include "hw_config.h"
#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_private/uart_share_hw_ctrl.h"
#include "hal/uart_ll.h"
#include "soc/uart_pins.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "sensors";

/* Both Add-on tasks share one bus lock. 1-Wire bit timing is
 * microsecond-critical, so temp_task holds it for a whole transaction and
 * occ_task holds it around its 100 ms busy-sample window. Without the lock the
 * higher-priority occupancy sampling preempts every 1-Wire transaction, so no
 * DS18B20 read ever completes. */
static SemaphoreHandle_t s_addon_bus;

/* Set once sensors_release_uart0() holds s_addon_bus for good. */
static volatile bool s_uart0_released;

/* Latest values cached by the sensor tasks. The management page reads these
 * instead of driving the 1-Wire bus itself — two masters on the same bus race
 * and make the on-demand probe miss the DS18B20 presence pulse. */
static volatile int16_t s_last_temp_centi;
static volatile bool    s_temp_valid;
static volatile int     s_last_duty = -1;

bool sensors_temp_get_centi(int16_t *out)
{
    if (!s_temp_valid) return false;
    if (out) *out = s_last_temp_centi;
    return true;
}

int sensors_occupancy_duty(void)
{
    return s_last_duty;
}

static const char *s_temp_err;

const char *sensors_temp_error(void)
{
    return s_temp_err ? s_temp_err : "no reading yet";
}

/* ========================== Dual-pin 1-Wire / DS18B20 ========================== */
/* The Shelly Plus Add-on uses an ISO7221A dual digital isolator.
 * TX pin (GPIO9)  = output: ESP32 sends commands to the DS18B20
 * RX pin (GPIO16) = input:  ESP32 reads responses from the DS18B20
 * Standard 1-Wire (single-pin) does not work due to the galvanic isolation. */

#define OW_TX  ADDON_ONEWIRE_TX_GPIO
#define OW_RX  ADDON_ONEWIRE_RX_GPIO

static inline void ow_tx_low(void)  { gpio_set_level(OW_TX, 0); }
static inline void ow_tx_high(void) { gpio_set_level(OW_TX, 1); }
static inline int  ow_rx_read(void) { return gpio_get_level(OW_RX); }

/* Interrupts stay off for the duration of a time slot: a single preemption
 * stretches the slot past the DS18B20's tolerance and corrupts the byte. */
static portMUX_TYPE s_ow_mux = portMUX_INITIALIZER_UNLOCKED;

static bool ow_reset(void)
{
    /* Wait until bus idle (RX=HIGH) */
    uint8_t retries = 125;
    do {
        if (--retries == 0) return false;
        esp_rom_delay_us(2);
    } while (!ow_rx_read());

    /* 480 µs reset pulse via TX */
    portENTER_CRITICAL(&s_ow_mux);
    ow_tx_low();
    esp_rom_delay_us(480);
    ow_tx_high();
    esp_rom_delay_us(70);
    bool present = !ow_rx_read();
    portEXIT_CRITICAL(&s_ow_mux);
    esp_rom_delay_us(410);
    return present;
}

static void ow_write_bit(int b)
{
    portENTER_CRITICAL(&s_ow_mux);
    ow_tx_low();
    if (b) {
        esp_rom_delay_us(10);
        ow_tx_high();
        esp_rom_delay_us(55);
    } else {
        esp_rom_delay_us(65);
        ow_tx_high();
        esp_rom_delay_us(5);
    }
    portEXIT_CRITICAL(&s_ow_mux);
}

static int ow_read_bit(void)
{
    portENTER_CRITICAL(&s_ow_mux);
    ow_tx_low();
    esp_rom_delay_us(3);
    ow_tx_high();
    esp_rom_delay_us(9);
    int v = ow_rx_read();
    esp_rom_delay_us(53);
    portEXIT_CRITICAL(&s_ow_mux);
    return v;
}

/* Wiring check: the RX line must mirror what TX drives, because both sides of
 * the isolator sit on the same open-drain 1-Wire bus. RX staying high while TX
 * is low means our reset pulse never reaches the bus at all. */
static void ow_loopback_probe(int *lo_out, int *hi_out)
{
    ow_tx_low();
    esp_rom_delay_us(200);
    int lo = ow_rx_read();
    ow_tx_high();
    esp_rom_delay_us(200);
    int hi = ow_rx_read();
    ESP_LOGI(TAG, "1-Wire loopback: TX=0 -> RX=%d (expect 0), TX=1 -> RX=%d (expect 1)",
             lo, hi);
    if (lo_out) *lo_out = lo;
    if (hi_out) *hi_out = hi;
}

#define OW_SCAN_SAMPLES   60
#define OW_SCAN_STEP_US    5

/* Sample the bus for 300 us after a reset pulse instead of at the single 70 us
 * point, so a presence pulse that falls outside the standard window is still
 * visible. */
static void ow_presence_scan(int *first_us, int *last_us)
{
    int s[OW_SCAN_SAMPLES];

    portENTER_CRITICAL(&s_ow_mux);
    ow_tx_low();
    esp_rom_delay_us(480);
    ow_tx_high();
    for (int i = 0; i < OW_SCAN_SAMPLES; i++) {
        s[i] = ow_rx_read();
        esp_rom_delay_us(OW_SCAN_STEP_US);
    }
    portEXIT_CRITICAL(&s_ow_mux);
    esp_rom_delay_us(410);

    int first = -1, last = -1;
    for (int i = 0; i < OW_SCAN_SAMPLES; i++) {
        if (!s[i]) {
            if (first < 0) first = i;
            last = i;
        }
    }
    if (first < 0) {
        ESP_LOGW(TAG, "presence scan: RX stayed high for %d us after the reset pulse",
                 OW_SCAN_SAMPLES * OW_SCAN_STEP_US);
    } else {
        ESP_LOGW(TAG, "presence scan: RX low from %d us to %d us after the reset pulse",
                 first * OW_SCAN_STEP_US, (last + 1) * OW_SCAN_STEP_US);
    }
    if (first_us) *first_us = (first < 0) ? -1 : first * OW_SCAN_STEP_US;
    if (last_us)  *last_us  = (last  < 0) ? -1 : (last + 1) * OW_SCAN_STEP_US;
}

/* Who owns the pins: an internal pull-down that still reads high means
 * something drives RX actively (a peripheral that was not released), while
 * following the internal pulls means the line is floating and the Add-on bus
 * never reaches the pin. Reading TX back while driving it low shows whether
 * our own output actually takes effect. */
static void ow_pin_ownership_probe(int *rx_pd, int *rx_pu, int *tx_readback)
{
    gpio_config_t pd = {
        .pin_bit_mask = (1ULL << OW_RX),
        .mode         = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&pd);
    esp_rom_delay_us(200);
    int lvl_pd = ow_rx_read();

    gpio_config_t pu = {
        .pin_bit_mask = (1ULL << OW_RX),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&pu);
    esp_rom_delay_us(200);
    int lvl_pu = ow_rx_read();

    /* Restore the plain input the 1-Wire code expects. */
    gpio_config_t plain = {
        .pin_bit_mask = (1ULL << OW_RX),
        .mode         = GPIO_MODE_INPUT,
    };
    gpio_config(&plain);

    /* Output with the input buffer on, so gpio_get_level() reports the actual
     * pad level rather than the register we wrote. */
    gpio_config_t tx_io = {
        .pin_bit_mask = (1ULL << OW_TX),
        .mode         = GPIO_MODE_INPUT_OUTPUT,
    };
    gpio_config(&tx_io);
    ow_tx_low();
    esp_rom_delay_us(200);
    int tx_lvl = gpio_get_level(OW_TX);
    ow_tx_high();

    ESP_LOGI(TAG, "pin ownership: RX pull-down reads %d (0 = floating, 1 = driven high), "
                  "RX pull-up reads %d, TX reads %d while driven low (1 = pin held by something else)",
             lvl_pd, lvl_pu, tx_lvl);

    if (rx_pd)       *rx_pd = lvl_pd;
    if (rx_pu)       *rx_pu = lvl_pu;
    if (tx_readback) *tx_readback = tx_lvl;
}

static void ow_write_byte(uint8_t b)
{
    for (int i = 0; i < 8; i++) {
        ow_write_bit(b & 1);
        b >>= 1;
    }
}

static uint8_t ow_read_byte(void)
{
    uint8_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= (ow_read_bit() << i);
    }
    return v;
}

static uint8_t ow_crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0;
    for (int i = 0; i < len; i++) {
        uint8_t b = data[i];
        for (int j = 0; j < 8; j++) {
            uint8_t mix = (crc ^ b) & 1;
            crc >>= 1;
            if (mix) crc ^= 0x8C;
            b >>= 1;
        }
    }
    return crc;
}

/* A bus stuck low reads nine 0x00 bytes, and nine 0x00 bytes have CRC8 0 — so
 * the CRC check passes and the caller reports a perfectly plausible 0.00 C. A
 * bus stuck high reads all 0xFF the same way. Reject both. */
static bool ow_scratchpad_degenerate(const uint8_t *sc)
{
    int zeros = 0, ones = 0;
    for (int i = 0; i < 9; i++) {
        if (sc[i] == 0x00) zeros++;
        if (sc[i] == 0xFF) ones++;
    }
    return zeros == 9 || ones == 9;
}

static bool ds18b20_read_centi_c(int16_t *out)
{
    if (!ow_reset()) {
        s_temp_err = "no presence pulse";
        return false;
    }
    ow_write_byte(0xCC);  /* Skip ROM */
    ow_write_byte(0x44);  /* Convert T */
    vTaskDelay(pdMS_TO_TICKS(800));  /* 12-bit max conversion */

    if (!ow_reset()) {
        s_temp_err = "no presence pulse after conversion";
        return false;
    }
    ow_write_byte(0xCC);
    ow_write_byte(0xBE);  /* Read Scratchpad */

    uint8_t sc[9];
    for (int i = 0; i < 9; i++) sc[i] = ow_read_byte();

    if (ow_crc8(sc, 8) != sc[8]) {
        ESP_LOGW(TAG, "scratchpad CRC mismatch: %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                 sc[0], sc[1], sc[2], sc[3], sc[4], sc[5], sc[6], sc[7], sc[8]);
        s_temp_err = "scratchpad CRC mismatch";
        return false;
    }

    if (ow_scratchpad_degenerate(sc)) {
        s_temp_err = "bus stuck (all-zero/all-ff scratchpad), no sensor answering";
        return false;
    }

    int16_t raw = (int16_t)((sc[1] << 8) | sc[0]);
    if (raw == 0x0550) {
        s_temp_err = "85.00 C power-on default, conversion did not run";
        return false;
    }

    /* raw is in 1/16 °C. Convert to centi-°C:  raw * 100 / 16 */
    *out = (int16_t)(((int32_t)raw * 100) / 16);
    return true;
}

/* One transaction while holding the Add-on bus, so the occupancy sampling
 * cannot run in between, with a few retries for transient bus glitches. */
static bool ds18b20_read_locked(int16_t *out)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        xSemaphoreTake(s_addon_bus, portMAX_DELAY);
        bool ok = ds18b20_read_centi_c(out);
        xSemaphoreGive(s_addon_bus);
        if (ok) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

static temp_cb_t s_temp_cb;
static void temp_task(void *arg)
{
    /* TX pin: output, idle high */
    gpio_config_t tx_cfg = {
        .pin_bit_mask = (1ULL << OW_TX),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&tx_cfg);
    ow_tx_high();

    /* RX pin: input (gpio_reset_pin already called in sensors_init;
     * Add-on has its own 4.7kΩ pull-up via isolator) */
    gpio_config_t rx_cfg = {
        .pin_bit_mask = (1ULL << OW_RX),
        .mode = GPIO_MODE_INPUT,
    };
    gpio_config(&rx_cfg);

    ESP_LOGI(TAG, "1-Wire TX=GPIO%d RX=GPIO%d, RX idle level %d (expect 1)",
             OW_TX, OW_RX, ow_rx_read());
    ow_loopback_probe(NULL, NULL);

    bool failing = false;
    while (1) {
        int16_t centi = 0;
        if (ds18b20_read_locked(&centi)) {
            s_last_temp_centi = centi;
            s_temp_valid = true;
            failing = false;
            if (s_temp_cb) s_temp_cb(centi);
            ESP_LOGI(TAG, "temp = %d.%02d °C", centi / 100, abs(centi % 100));
        } else if (!failing) {
            /* Logged once per failure streak: without a DS18B20 on the Add-on
             * this would repeat every interval. */
            failing = true;
            s_temp_valid = false;
            ESP_LOGW(TAG, "DS18B20 read failed: %s (RX level %d)", s_temp_err, ow_rx_read());
            xSemaphoreTake(s_addon_bus, portMAX_DELAY);
            ow_loopback_probe(NULL, NULL);
            ow_presence_scan(NULL, NULL);
            xSemaphoreGive(s_addon_bus);
        }
        vTaskDelay(pdMS_TO_TICKS(TEMP_REPORT_INT_S * 1000));
    }
}

/* ========================== Occupancy (Analog IN as PWM duty cycle) ====== */

/* The Add-on encodes the 0–10 V Analog IN voltage as a PWM duty cycle on
 * GPIO17.  A single gpio_get_level() catches a random point in the PWM
 * waveform, so we sample rapidly over a 100 ms window and compute the
 * percentage of HIGH samples.  A duty cycle above OCC_DUTY_THRESHOLD_PCT
 * means "occupied". */

#define OCC_SAMPLE_WINDOW_US  100000   /* 100 ms measurement window */
#define OCC_SAMPLE_INTERVAL_US   100   /* 100 µs between samples   */
#define OCC_DUTY_THRESHOLD_PCT    25   /* ≥25 % duty (≈2.5 V) → occupied */

static occupancy_cb_t s_occ_cb;
static analog_cb_t s_analog_cb;

/* The window is sampled in 10 ms chunks with a tick of sleep in between, and
 * occ_task runs just above idle. Busy-sampling 100 ms in one go at priority 5
 * took a third of the CPU in blocks that froze the CHIP task (priority 1) and
 * halved the time left to OpenThread and httpd; with WiFi on next to Thread
 * their queues then filled the heap (PacketBuffer pool EMPTY, send : 11). */
#define OCC_CHUNK_US           10000

static int measure_duty_pct(void)
{
    int high = 0, total = 0;
    for (int chunk = 0; chunk < OCC_SAMPLE_WINDOW_US; chunk += OCC_CHUNK_US) {
        xSemaphoreTake(s_addon_bus, portMAX_DELAY);
        for (int us = 0; us < OCC_CHUNK_US; us += OCC_SAMPLE_INTERVAL_US) {
            if (gpio_get_level(ADDON_ANALOG_GPIO)) high++;
            total++;
            esp_rom_delay_us(OCC_SAMPLE_INTERVAL_US);
        }
        xSemaphoreGive(s_addon_bus);
        vTaskDelay(1);
    }
    return (high * 100) / total;
}

static void occ_task(void *arg)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << ADDON_ANALOG_GPIO),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    int last_occ = -1;
    for (;;) {
        int duty = measure_duty_pct();
        s_last_duty = duty;
        if (s_analog_cb) s_analog_cb((uint8_t)duty);
        int occ  = (duty >= OCC_DUTY_THRESHOLD_PCT) ? 1 : 0;
        if (occ != last_occ) {
            last_occ = occ;
            if (s_occ_cb) s_occ_cb(occ == 1);
            ESP_LOGI(TAG, "occupancy = %s (duty %d%%)", occ ? "occupied" : "clear", duty);
        }
        vTaskDelay(pdMS_TO_TICKS(OCC_DEBOUNCE_MS));
    }
}

/* ========================== init ========================== */

void sensors_init(temp_cb_t temp_cb, occupancy_cb_t occ_cb, analog_cb_t analog_cb)
{
    s_temp_cb   = temp_cb;
    s_occ_cb    = occ_cb;
    s_analog_cb = analog_cb;

    if (!hw_profile()->has_addon) {
        /* Add-on inputs (DS18B20 1-Wire + analog occupancy) only exist on the
         * full-size Shelly 1 Gen4. Mini/PM have no Add-on connector — skip the
         * sensor tasks so their GPIOs are left untouched. */
        ESP_LOGI(TAG, "no Add-on on this device — sensor tasks skipped");
        return;
    }

    if (settings_uart_console_get()) {
        /* UART console: skip the sensor tasks so GPIO16 (U0TXD) and GPIO17
         * (U0RXD) stay with UART0 for serial debugging via the J6 header.
         * temp_task and occ_task reconfigure them as 1-Wire RX and GPIO input,
         * which kills serial output. GPIO9 (1-Wire TX) is also kept free. */
        ESP_LOGW(TAG, "UART console ON: Add-on sensor tasks skipped (GPIO9/16/17 kept free)");
    } else {
        /* GPIO16/17 are UART0 TX/RX by default on the ESP32-C6.
         *
         * UART0 is the console UART, so uart_driver_delete leaves its clock
         * on and the UART0 module keeps its internal pull-up active on GPIO17,
         * making gpio_get_level() always return 1. After the driver teardown
         * switch the UART0 bus clock off explicitly. The source clock stays
         * on: uart_param_config() does not re-enable it for the console UART,
         * so sensors_release_uart0() would leave UART0 without a clock and
         * the first log line that fills its FIFO would hang until the
         * watchdog resets the chip. */
        uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0);
        uart_driver_delete(UART_NUM_0);
        HP_UART_BUS_CLK_ATOMIC() {
            uart_ll_enable_bus_clock(UART_NUM_0, false);
        }
        gpio_reset_pin(OW_RX);    /* GPIO16 — 1-Wire RX / UART0 TX */
        gpio_reset_pin(ADDON_ANALOG_GPIO);   /* GPIO17 — occupancy / UART0 RX */

        s_addon_bus = xSemaphoreCreateMutex();
        if (!s_addon_bus) {
            ESP_LOGE(TAG, "cannot create Add-on bus mutex — sensor tasks not started");
            return;
        }

        xTaskCreate(temp_task, "temp_task", 3072, NULL, 5, NULL);
        xTaskCreate(occ_task,  "occ_task",  2560, NULL, tskIDLE_PRIORITY + 1, NULL);
    }
}

bool sensors_own_uart0_pins(void)
{
    return s_addon_bus && !s_uart0_released;
}

void sensors_release_uart0(void)
{
    if (!sensors_own_uart0_pins()) return;

    /* Never given back: both sensor tasks block on it until the next reboot. */
    xSemaphoreTake(s_addon_bus, portMAX_DELAY);
    s_uart0_released = true;
    s_temp_valid = false;
    s_last_duty = -1;
    s_temp_err = "sensors paused, GPIO16/17 handed back to the UART0 console";

    /* occ_task left a pull-down on RX; an idle UART line must float high. */
    gpio_pulldown_dis(U0RXD_GPIO_NUM);
    gpio_pullup_en(U0RXD_GPIO_NUM);

    const uart_config_t cfg = {
        .baud_rate  = CONFIG_ESP_CONSOLE_UART_BAUDRATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config(UART_NUM_0, &cfg);
    if (err == ESP_OK)
        err = uart_set_pin(UART_NUM_0, U0TXD_GPIO_NUM, U0RXD_GPIO_NUM,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    ESP_LOGW(TAG, "UART0 console on GPIO%d/%d %s, Add-on sensors paused until reboot",
             U0TXD_GPIO_NUM, U0RXD_GPIO_NUM, err == ESP_OK ? "restored" : "restore FAILED");
}

/* ========================== On-demand 1-Wire diagnostics ================= */

size_t sensors_ow_probe(char *out, size_t out_size)
{
    if (!out || out_size == 0) return 0;
    out[0] = '\0';

    if (!hw_profile()->has_addon) {
        return snprintf(out, out_size, "no Add-on on this hardware profile\n");
    }
    if (settings_uart_console_get()) {
        return snprintf(out, out_size,
                        "UART console is ON: sensor tasks are not running and "
                        "GPIO%d/%d are left to UART0\n", OW_TX, OW_RX);
    }
    if (s_uart0_released) {
        return snprintf(out, out_size,
                        "UART0 console restored (6x PCB button): sensor tasks "
                        "paused until reboot\n");
    }
    if (!s_addon_bus) {
        return snprintf(out, out_size, "Add-on bus mutex missing — sensor tasks never started\n");
    }

    int rx_pd = -1, rx_pu = -1, tx_rb = -1, lo = -1, hi = -1, first = -1, last = -1;
    int16_t centi = 0;
    bool read_ok;

    xSemaphoreTake(s_addon_bus, portMAX_DELAY);
    int idle = ow_rx_read();
    ow_pin_ownership_probe(&rx_pd, &rx_pu, &tx_rb);
    ow_loopback_probe(&lo, &hi);
    ow_presence_scan(&first, &last);
    read_ok = ds18b20_read_centi_c(&centi);
    xSemaphoreGive(s_addon_bus);

    size_t n = 0;
    n += snprintf(out + n, out_size - n, "TX=GPIO%d RX=GPIO%d, RX idle level %d (expect 1)\n",
                  OW_TX, OW_RX, idle);
    n += snprintf(out + n, out_size - n,
                  "pin ownership: RX with pull-down reads %d, with pull-up reads %d, "
                  "TX reads %d while driven low\n", rx_pd, rx_pu, tx_rb);
    n += snprintf(out + n, out_size - n,
                  "  %s\n",
                  rx_pd == 1 ? "RX is driven high by something else — not the Add-on bus"
                             : (rx_pu == 1 ? "RX follows the internal pulls — line floating, bus not reaching the pin"
                                           : "RX is held low"));
    n += snprintf(out + n, out_size - n,
                  "  %s\n",
                  tx_rb == 1 ? "TX does not go low when driven — pin held by something else"
                             : "TX goes low when driven");
    n += snprintf(out + n, out_size - n,
                  "loopback: TX=0 -> RX=%d (expect 0), TX=1 -> RX=%d (expect 1)\n", lo, hi);
    if (first < 0) {
        n += snprintf(out + n, out_size - n,
                      "presence scan: RX stayed high for %d us after the reset pulse\n",
                      OW_SCAN_SAMPLES * OW_SCAN_STEP_US);
    } else {
        n += snprintf(out + n, out_size - n,
                      "presence scan: RX low from %d us to %d us after the reset pulse\n",
                      first, last);
    }
    if (read_ok) {
        n += snprintf(out + n, out_size - n, "read: %d.%02d C\n", centi / 100, abs(centi % 100));
    } else {
        n += snprintf(out + n, out_size - n, "read failed: %s\n", sensors_temp_error());
    }
    return n;
}

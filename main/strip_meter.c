/*
 * Power Strip 4 Gen4 meters — see strip_meter.h.
 *
 * ADE7953 over SPI: send the 16-bit register address (MSB first) and a command
 * byte (0x80 read, 0x00 write), then the data MSB first. The register width
 * follows from the address (0x0xx 8-bit, 0x1xx 16-bit, 0x2xx 24-bit).
 *
 * BL0973 over SPI, as the PowerStrip 2.2.0 stock image does it: read = 0x82,
 * register, then 3 data bytes (MSB first) and a checksum; write = 0x81,
 * register, 3 data bytes, checksum. checksum = ~(cmd + reg + data bytes).
 *
 * The stock image drives GPIO19 high before the meters start and reads the IRQ
 * lines on GPIO5/GPIO6, while community hardware measurements list GPIO6/GPIO7.
 * The driver polls the meters and only logs the level of GPIO5, GPIO6 and GPIO7
 * so a hardware test can tell which pins really carry the IRQs.
 *
 * ADE7953 scaling: VRMS/IRMS read 9032007 and AWATT 4862401 at full-scale
 * inputs (datasheet), so counts per watt follow from counts per volt and per
 * amp. Outlet n is meter n/2, channel A (even n) or B (odd n); this mapping is
 * not yet confirmed on hardware.
 */

#include "strip_meter.h"
#include "hw_config.h"
#include "relay.h"
#include "stock_fw.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "strip_meter";

#define STRIP_SPI_HOST   SPI2_HOST
#define N_METERS         2
#define ADE_HZ           1000000
#define BL_HZ            700000
#define ADE_POLL_MS      1000
#define LOG_EVERY        10      /* ADE polls between log lines */
#define BL_POLL_MS       30000
#define BL_DUMP_REGS     0x20

/* ADE7953 registers */
#define ADE_VERSION  0x702   /* 8-bit */
#define ADE_UNLOCK   0x0FE   /* 8-bit, 0xAD unlocks 0x120 */
#define ADE_CONFIG   0x120   /* 16-bit, datasheet optimum setting 0x30 */
#define ADE_PERIOD   0x10E   /* 16-bit */
#define ADE_AWATT    0x212
#define ADE_BWATT    0x213
#define ADE_IRMSA    0x21A
#define ADE_IRMSB    0x21B
#define ADE_VRMS     0x21C
#define ADE_FCLK     223750.0f
#define ADE_RMS_FS   9032007.0f
#define ADE_WATT_FS  4862401.0f

#define BL_READ      0x82
#define BL_WRITE     0x81
#define BL_PROBE_REG 0x09

typedef enum { CHIP_NONE, CHIP_ADE7953, CHIP_BL0973 } chip_t;

typedef struct {
    bool     ok;
    uint32_t vrms, irms_a, irms_b, period;
    int32_t  watt_a, watt_b;
} ade_sample_t;

static chip_t s_chip = CHIP_NONE;
static spi_device_handle_t s_dev[N_METERS];
static bool s_present[N_METERS];
static ade_sample_t s_last[N_METERS];
static power_meter_reading_t s_outlet[STRIP_OUTLETS];
static bool s_outlet_valid[STRIP_OUTLETS];
/* s_last/s_outlet are written by strip_task and read by the dashboard (httpd task). */
static portMUX_TYPE s_last_mux = portMUX_INITIALIZER_UNLOCKED;
static strip_meter_cb_t s_cb;
static float s_vref, s_iref, s_pref;          /* counts per V / A / W */
static double s_energy_wh[STRIP_OUTLETS];      /* RAM only, resets on reboot */
static int64_t s_last_us;
static int s_irq_pins[] = { 5, 6, 7 };

static esp_err_t add_devices(int mode, int hz)
{
    const hw_profile_t *hw = hw_profile();
    const int cs[N_METERS] = { hw->pm_spi_cs0, hw->pm_spi_cs1 };
    for (int i = 0; i < N_METERS; i++) {
        spi_device_interface_config_t dev = {
            .mode = mode,
            .clock_speed_hz = hz,
            .spics_io_num = cs[i],
            .queue_size = 1,
        };
        esp_err_t err = spi_bus_add_device(STRIP_SPI_HOST, &dev, &s_dev[i]);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static void remove_devices(void)
{
    for (int i = 0; i < N_METERS; i++) {
        if (s_dev[i]) spi_bus_remove_device(s_dev[i]);
        s_dev[i] = NULL;
    }
}

static bool xfer(int m, const uint8_t *tx, uint8_t *rx, size_t len)
{
    spi_transaction_t t = {
        .length = len * 8,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    return spi_device_polling_transmit(s_dev[m], &t) == ESP_OK;
}

/* ---- ADE7953 ---- */

static bool ade_read(int m, uint16_t reg, int nbytes, uint32_t *out)
{
    uint8_t tx[7] = { (uint8_t)(reg >> 8), (uint8_t)reg, 0x80 };
    uint8_t rx[7] = { 0 };
    if (!xfer(m, tx, rx, 3 + nbytes)) return false;
    uint32_t v = 0;
    for (int i = 0; i < nbytes; i++) v = (v << 8) | rx[3 + i];
    *out = v;
    return true;
}

static bool ade_write(int m, uint16_t reg, int nbytes, uint32_t val)
{
    uint8_t tx[7] = { (uint8_t)(reg >> 8), (uint8_t)reg, 0x00 };
    uint8_t rx[7];
    for (int i = 0; i < nbytes; i++) tx[3 + i] = (uint8_t)(val >> (8 * (nbytes - 1 - i)));
    return xfer(m, tx, rx, 3 + nbytes);
}

static int32_t sext24(uint32_t v)
{
    return (v & 0x800000u) ? (int32_t)(v | 0xFF000000u) : (int32_t)v;
}

static bool ade_probe(int m)
{
    uint32_t ver = 0;
    /* A few reads first: the ADE7953 starts in I2C mode and switches to SPI
     * once it sees chip-select activity. */
    for (int i = 0; i < 3; i++) ade_read(m, ADE_VERSION, 1, &ver);
    if (!ade_read(m, ADE_VERSION, 1, &ver)) return false;
    ESP_LOGI(TAG, "meter %d: ADE7953 VERSION = 0x%02lx", m, (unsigned long)ver);
    return ver != 0x00 && ver != 0xFF;
}

static void ade_setup(int m)
{
    ade_write(m, ADE_UNLOCK, 1, 0xAD);
    ade_write(m, ADE_CONFIG, 2, 0x0030);
}

static void ade_poll(int m, bool log)
{
    ade_sample_t s = { 0 };
    uint32_t aw = 0, bw = 0;
    s.ok = ade_read(m, ADE_VRMS, 3, &s.vrms) &&
           ade_read(m, ADE_IRMSA, 3, &s.irms_a) &&
           ade_read(m, ADE_IRMSB, 3, &s.irms_b) &&
           ade_read(m, ADE_AWATT, 3, &aw) &&
           ade_read(m, ADE_BWATT, 3, &bw) &&
           ade_read(m, ADE_PERIOD, 2, &s.period);
    s.watt_a = sext24(aw);
    s.watt_b = sext24(bw);
    taskENTER_CRITICAL(&s_last_mux);
    s_last[m] = s;
    taskEXIT_CRITICAL(&s_last_mux);
    if (!s.ok) {
        if (log) ESP_LOGW(TAG, "meter %d: SPI read failed", m);
        return;
    }
    if (!log) return;
    float f = s.period ? ADE_FCLK / (float)(s.period + 1) : 0.0f;
    ESP_LOGI(TAG, "meter %d raw: VRMS=%lu IRMSA=%lu IRMSB=%lu AWATT=%ld BWATT=%ld PERIOD=%lu (%.2f Hz)",
             m, (unsigned long)s.vrms, (unsigned long)s.irms_a, (unsigned long)s.irms_b,
             (long)s.watt_a, (long)s.watt_b, (unsigned long)s.period, f);
}

/* Outlet n -> meter n/2, channel A (even) or B (odd). */
static void ade_publish(bool log)
{
    ade_sample_t last[N_METERS];
    taskENTER_CRITICAL(&s_last_mux);
    memcpy(last, s_last, sizeof(last));
    taskEXIT_CRITICAL(&s_last_mux);

    int64_t now = esp_timer_get_time();
    double hours = s_last_us ? (double)(now - s_last_us) / 3.6e9 : 0.0;
    s_last_us = now;

    power_meter_reading_t r[STRIP_OUTLETS] = { 0 };
    for (int n = 0; n < STRIP_OUTLETS; n++) {
        const ade_sample_t *a = &last[n / 2];
        if (!s_present[n / 2] || !a->ok) continue;
        bool chb = n & 1;
        r[n].voltage_v = (float)a->vrms / s_vref;
        r[n].current_a = (float)(chb ? a->irms_b : a->irms_a) / s_iref;
        /* Outlets only draw power; the sign depends on the shunt wiring. */
        r[n].power_w = fabsf((float)(chb ? a->watt_b : a->watt_a)) / s_pref;
        r[n].frequency_hz = a->period ? ADE_FCLK / (float)(a->period + 1) : 0.0f;
        s_energy_wh[n] += (double)r[n].power_w * hours;
        r[n].energy_wh = (float)s_energy_wh[n];
        r[n].valid = true;
    }

    taskENTER_CRITICAL(&s_last_mux);
    for (int n = 0; n < STRIP_OUTLETS; n++) {
        s_outlet[n] = r[n];
        s_outlet_valid[n] = r[n].valid;
    }
    taskEXIT_CRITICAL(&s_last_mux);

    for (int n = 0; n < STRIP_OUTLETS; n++) {
        if (!r[n].valid) continue;
        if (log) ESP_LOGI(TAG, "outlet %d: U=%.1fV I=%.3fA P=%.1fW E=%.1fWh f=%.2fHz", n + 1,
                          r[n].voltage_v, r[n].current_a, r[n].power_w, r[n].energy_wh,
                          r[n].frequency_hz);
        if (s_cb) s_cb(n, &r[n]);
    }
}

/* ---- BL0973 ---- */

static bool bl_read(int m, uint8_t reg, uint32_t *out, uint8_t *cks_out)
{
    uint8_t tx[6] = { BL_READ, reg };
    uint8_t rx[6] = { 0 };
    if (!xfer(m, tx, rx, sizeof(tx))) return false;
    uint8_t cks = (uint8_t)~(BL_READ + reg + rx[2] + rx[3] + rx[4]);
    if (cks_out) *cks_out = rx[5];
    *out = ((uint32_t)rx[2] << 16) | ((uint32_t)rx[3] << 8) | rx[4];
    return cks == rx[5];
}

static bool bl_probe(int m)
{
    uint32_t v = 0;
    uint8_t cks = 0;
    bool ok = bl_read(m, BL_PROBE_REG, &v, &cks);
    ESP_LOGI(TAG, "meter %d: BL0973 reg 0x%02x = 0x%06lx checksum 0x%02x %s",
             m, BL_PROBE_REG, (unsigned long)v, cks, ok ? "ok" : "bad");
    /* Same acceptance as stock: valid checksum that is not 0x00, 0xEE or 0xFF. */
    return ok && cks != 0x00 && cks != 0xFF && cks != 0xEE;
}

static void bl_poll(int m)
{
    char line[8 * 10 + 16];
    for (int base = 0; base < BL_DUMP_REGS; base += 8) {
        int pos = 0;
        for (int r = base; r < base + 8; r++) {
            uint32_t v;
            if (bl_read(m, (uint8_t)r, &v, NULL))
                pos += snprintf(line + pos, sizeof(line) - pos, " %06lx", (unsigned long)v);
            else
                pos += snprintf(line + pos, sizeof(line) - pos, " ------");
        }
        ESP_LOGI(TAG, "meter %d BL0973 regs 0x%02x:%s", m, base, line);
    }
}

/* ---- task ---- */

static void log_irq_levels(void)
{
    ESP_LOGI(TAG, "IRQ levels: GPIO5=%d GPIO6=%d GPIO7=%d | relays %d%d%d%d",
             gpio_get_level(5), gpio_get_level(6), gpio_get_level(7),
             relay_get_ch(0), relay_get_ch(1), relay_get_ch(2), relay_get_ch(3));
}

static void strip_task(void *arg)
{
    for (unsigned tick = 0;; tick++) {
        if (s_chip == CHIP_ADE7953) {
            bool log = tick % LOG_EVERY == 0;
            if (log) log_irq_levels();
            for (int m = 0; m < N_METERS; m++) if (s_present[m]) ade_poll(m, log);
            ade_publish(log);
            vTaskDelay(pdMS_TO_TICKS(ADE_POLL_MS));
        } else {
            log_irq_levels();
            for (int m = 0; m < N_METERS; m++) if (s_present[m]) bl_poll(m);
            vTaskDelay(pdMS_TO_TICKS(BL_POLL_MS));
        }
    }
}

int strip_meter_outlets(void)
{
    static int s_outlets = -1;
    if (s_outlets < 0) {
        /* Only the EU model (ADE7953) is scaled; an unreadable model gets no
         * endpoints rather than four that a BL0973 would never update. */
        char model[48] = "";
        bool eu = stock_fw_read_model(model, sizeof(model)) == ESP_OK && strstr(model, "EU");
        s_outlets = eu ? STRIP_OUTLETS : 0;
    }
    return s_outlets;
}

esp_err_t strip_meter_init(strip_meter_cb_t cb)
{
    const hw_profile_t *hw = hw_profile();
    s_cb = cb;
    s_vref = hw->pm_uref;
    s_iref = hw->pm_iref;
    s_pref = ADE_WATT_FS * s_vref * s_iref / (ADE_RMS_FS * ADE_RMS_FS);

    if (hw->pm_enable_gpio >= 0) {
        gpio_hold_dis(hw->pm_enable_gpio);
        gpio_set_direction(hw->pm_enable_gpio, GPIO_MODE_OUTPUT);
        gpio_set_level(hw->pm_enable_gpio, 1);
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_LOGI(TAG, "GPIO%d driven high (meter enable)", hw->pm_enable_gpio);
    }

    gpio_config_t irq = { .mode = GPIO_MODE_INPUT };
    for (size_t i = 0; i < sizeof(s_irq_pins) / sizeof(s_irq_pins[0]); i++)
        irq.pin_bit_mask |= 1ULL << s_irq_pins[i];
    gpio_config(&irq);

    spi_bus_config_t bus = {
        .sclk_io_num = hw->pm_spi_sclk,
        .mosi_io_num = hw->pm_spi_mosi,
        .miso_io_num = hw->pm_spi_miso,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    esp_err_t err = spi_bus_initialize(STRIP_SPI_HOST, &bus, SPI_DMA_DISABLED);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "SPI SCLK=GPIO%d MOSI=GPIO%d MISO=GPIO%d CS=GPIO%d/GPIO%d",
             hw->pm_spi_sclk, hw->pm_spi_mosi, hw->pm_spi_miso, hw->pm_spi_cs0, hw->pm_spi_cs1);

    int found = 0;
    if (add_devices(3, ADE_HZ) == ESP_OK) {
        for (int m = 0; m < N_METERS; m++) found += (s_present[m] = ade_probe(m));
    }
    if (found) {
        s_chip = CHIP_ADE7953;
        for (int m = 0; m < N_METERS; m++) if (s_present[m]) ade_setup(m);
    } else {
        remove_devices();
        if (add_devices(1, BL_HZ) == ESP_OK) {
            for (int m = 0; m < N_METERS; m++) found += (s_present[m] = bl_probe(m));
        }
        if (found) s_chip = CHIP_BL0973;
    }

    if (!found) {
        ESP_LOGW(TAG, "no ADE7953 or BL0973 answers on SPI");
    } else {
        ESP_LOGI(TAG, "%s found: meter 0 %s, meter 1 %s",
                 s_chip == CHIP_ADE7953 ? "ADE7953" : "BL0973",
                 s_present[0] ? "yes" : "no", s_present[1] ? "yes" : "no");
    }

    if (xTaskCreate(strip_task, "strip_meter", 3584, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_FAIL;
    }
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

bool strip_meter_get(int outlet, power_meter_reading_t *out)
{
    if (outlet < 0 || outlet >= STRIP_OUTLETS || !out) return false;
    taskENTER_CRITICAL(&s_last_mux);
    bool ok = s_outlet_valid[outlet];
    *out = s_outlet[outlet];
    taskEXIT_CRITICAL(&s_last_mux);
    return ok;
}

void strip_meter_status(char *buf, size_t len)
{
    if (s_chip == CHIP_NONE) {
        snprintf(buf, len, "no ADE7953/BL0973 found on SPI (see log)");
    } else if (s_chip == CHIP_BL0973) {
        snprintf(buf, len, "probe: BL0973 meter 0 %s, meter 1 %s, raw registers in the log",
                 s_present[0] ? "found" : "missing", s_present[1] ? "found" : "missing");
    } else {
        power_meter_reading_t r[STRIP_OUTLETS];
        bool ok[STRIP_OUTLETS], any = false;
        for (int n = 0; n < STRIP_OUTLETS; n++) any |= ok[n] = strip_meter_get(n, &r[n]);
        if (!any) {
            snprintf(buf, len, "waiting for ADE7953...");
            return;
        }
        int n0 = ok[0] ? 0 : ok[1] ? 1 : ok[2] ? 2 : 3;
        int pos = snprintf(buf, len, "%.1f V, %.2f Hz", r[n0].voltage_v, r[n0].frequency_hz);
        for (int n = 0; n < STRIP_OUTLETS && pos > 0 && (size_t)pos < len; n++) {
            if (ok[n]) pos += snprintf(buf + pos, len - pos, " | %d: %.3f A %.1f W %.1f Wh",
                                       n + 1, r[n].current_a, r[n].power_w, r[n].energy_wh);
            else pos += snprintf(buf + pos, len - pos, " | %d: -", n + 1);
        }
    }
}

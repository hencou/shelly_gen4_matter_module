/*
 * Power Strip 4 Gen4 meter probe — see strip_meter.h.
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
 * This probe polls the meters and only logs the level of GPIO5, GPIO6 and GPIO7
 * so a hardware test can tell which pins really carry the IRQs.
 */

#include "strip_meter.h"
#include "hw_config.h"
#include "relay.h"

#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "strip_meter";

#define STRIP_SPI_HOST   SPI2_HOST
#define N_METERS         2
#define ADE_HZ           1000000
#define BL_HZ            700000
#define POLL_MS          10000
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
/* s_last is written by strip_task and read by the dashboard (httpd task). */
static portMUX_TYPE s_last_mux = portMUX_INITIALIZER_UNLOCKED;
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

static void ade_poll(int m)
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
        ESP_LOGW(TAG, "meter %d: SPI read failed", m);
        return;
    }
    float f = s.period ? ADE_FCLK / (float)(s.period + 1) : 0.0f;
    ESP_LOGI(TAG, "meter %d raw: VRMS=%lu IRMSA=%lu IRMSB=%lu AWATT=%ld BWATT=%ld PERIOD=%lu (%.2f Hz)",
             m, (unsigned long)s.vrms, (unsigned long)s.irms_a, (unsigned long)s.irms_b,
             (long)s.watt_a, (long)s.watt_b, (unsigned long)s.period, f);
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
    for (;;) {
        log_irq_levels();
        for (int m = 0; m < N_METERS; m++) {
            if (!s_present[m]) continue;
            if (s_chip == CHIP_ADE7953) ade_poll(m);
            else bl_poll(m);
        }
        vTaskDelay(pdMS_TO_TICKS(s_chip == CHIP_BL0973 ? 3 * POLL_MS : POLL_MS));
    }
}

esp_err_t strip_meter_init(void)
{
    const hw_profile_t *hw = hw_profile();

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

void strip_meter_status(char *buf, size_t len)
{
    if (s_chip == CHIP_NONE) {
        snprintf(buf, len, "probe: no ADE7953/BL0973 found on SPI (see log)");
    } else if (s_chip == CHIP_BL0973) {
        snprintf(buf, len, "probe: BL0973 meter 0 %s, meter 1 %s, raw registers in the log",
                 s_present[0] ? "found" : "missing", s_present[1] ? "found" : "missing");
    } else {
        ade_sample_t last[N_METERS];
        taskENTER_CRITICAL(&s_last_mux);
        memcpy(last, s_last, sizeof(last));
        taskEXIT_CRITICAL(&s_last_mux);
        snprintf(buf, len, "probe (raw, uncalibrated): M0 V=%lu IA=%lu IB=%lu | M1 V=%lu IA=%lu IB=%lu",
                 (unsigned long)last[0].vrms, (unsigned long)last[0].irms_a,
                 (unsigned long)last[0].irms_b, (unsigned long)last[1].vrms,
                 (unsigned long)last[1].irms_a, (unsigned long)last[1].irms_b);
    }
}

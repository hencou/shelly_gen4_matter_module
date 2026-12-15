/*
 * Runtime hardware profile selection. See hw_config.h.
 *
 * Pin assignments per device, recovered from the official Shelly stock
 * firmware images (2.0.0, app codes S1G4 / Mini1G4 / S1PMG4 / S2PMG4; i4 Gen4
 * from I4G4 2.2.0-beta1) by disassembling the peripheral constructors.
 * STOCK_GPIO.md documents how each value was proven.
 *
 *   Function      | 1 Gen4 | 1 Mini Gen4 | 1PM Gen4              | 2PM Gen4
 *   Relay         | GPIO5  | GPIO10      | GPIO4                | GPIO5 + GPIO3
 *   Switch input  | GPIO10 | GPIO12      | GPIO10               | GPIO11 + GPIO10
 *   Button        | GPIO4  | GPIO22      | GPIO1                | GPIO12
 *   Status LED    | GPIO15 | GPIO5       | GPIO11               | GPIO18  (all active-low)
 *   Power meter   | -      | -           | BL0942 UART1         | ADE7953 I2C
 *                 |        |             | GPIO7 + GPIO6        | IRQ=GPIO19
 *   Add-on        | yes    | no          | yes                  | yes
 *   Add-on Dig IN | GPIO18 | -           | GPIO12               | GPIO1
 *   Board NTC     | -      | GPIO4       | GPIO3                | GPIO4
 *
 * Only the Mini lacks the Shelly Plus Add-on connector (its firmware carries
 * no 1-Wire/DHT code at all); the other three expose it. Analog IN (GPIO17)
 * and 1-Wire (GPIO16/GPIO9) are the same on every model — only Digital IN
 * moves, so it lives in the profile instead of Kconfig.
 *
 * i4 Gen4: no relay; SW1..SW4 = GPIO10 / GPIO7 / GPIO6 / GPIO5, button GPIO4,
 * status LED GPIO11. The Add-on J6 header has the same layout as on the other
 * models, so 1-Wire (GPIO16/GPIO9) and Analog IN (GPIO17) are the fixed UART0 /
 * boot-strap pins of the ESP32-C6. Digital IN (J6 pin 1) differs per model and
 * is not established for the i4, so it stays off.
 *
 * 1PM Mini Gen4: relay GPIO10, switch GPIO12, button GPIO22, LED GPIO5, BL0942
 * TX GPIO20 / RX GPIO19, NTC GPIO4. EM Mini Gen4: the same without relay and
 * switch. Plug US Gen4: relay GPIO4, button GPIO7, 12 x WS2812 ring on GPIO6,
 * BL0942 TX GPIO18 / RX GPIO19. These three maps and the BL0942 scaling come
 * from community hardware measurements, not from the stock images.
 *
 * Power Strip 4 Gen4: relays 1-4 = GPIO4 / GPIO2 / GPIO3 / GPIO1, buttons 1-4 =
 * GPIO20 / GPIO22 / GPIO23 / GPIO21, 12 x WS2812 (3 per outlet) on GPIO18 and
 * two meter ICs on SPI (SCLK 13, MOSI 11, MISO 12, CS 15 / 10), all from
 * community hardware measurements. From the PowerStrip 2.2.0 stock image: the
 * NTC on GPIO0 (B=3950), GPIO19 driven high before the meters start, ADE7953 on
 * the EU model and BL0973 on the US model.
 *
 * Not taken from stock: the ADE7953 I2C SDA/SCL pins. Stock reads those from
 * the device configuration in NVS rather than hardcoding them, so they cannot
 * be extracted from the image; the values below are unverified.
 */

#include "hw_config.h"

#include "esp_log.h"
#include "nvs.h"
#include "stock_fw.h"

static const char *TAG = "hw_config";
static const char *NVS_NS  = "hw";
static const char *NVS_KEY = "dev_type";

static const hw_profile_t s_profiles[HW_TYPE_COUNT] = {
    [HW_1_GEN4] = {
        .type = HW_1_GEN4, .name = "Shelly 1 Gen4",
        .relay_gpio = 5, .relay2_gpio = -1,
        .switch_gpio = 10, .switch2_gpio = -1, .button_gpio = 4,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 15, .led_active_high = false,
        .has_addon = true, .addon_digital_gpio = 18,
        .has_pm = false, .pm_type = PM_NONE,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = -1,
    },
    [HW_1_MINI_GEN4] = {
        .type = HW_1_MINI_GEN4, .name = "Shelly 1 Mini Gen4",
        .relay_gpio = 10, .relay2_gpio = -1,
        .switch_gpio = 12, .switch2_gpio = -1, .button_gpio = 22,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 5, .led_active_high = false,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = false, .pm_type = PM_NONE,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = 4,
    },
    [HW_1PM_GEN4] = {
        .type = HW_1PM_GEN4, .name = "Shelly 1PM Gen4",
        .relay_gpio = 4, .relay2_gpio = -1,
        .switch_gpio = 10, .switch2_gpio = -1, .button_gpio = 1,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 11, .led_active_high = false,
        .has_addon = true, .addon_digital_gpio = 12,
        .has_pm = true, .pm_type = PM_BL0942,
        .pm_uart_tx = 6, .pm_uart_rx = 7,
        .pm_uref = 14462.09548f, .pm_iref = 253772.51527f,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = 3,
    },
    [HW_2PM_GEN4] = {
        /* Relays GPIO5/GPIO3 and switches GPIO11/GPIO10 per the per-model pin
         * table stock keys on "S4SW-002P16EU". The human-readable "GPIO Pinout"
         * table on esphome.io swaps relay/switch on these four pins; stock is
         * the authority here. */
        .type = HW_2PM_GEN4, .name = "Shelly 2PM Gen4",
        .relay_gpio = 5, .relay2_gpio = 3,
        .switch_gpio = 11, .switch2_gpio = 10, .button_gpio = 12,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 18, .led_active_high = false,
        .has_addon = true, .addon_digital_gpio = 1,
        .has_pm = true, .pm_type = PM_ADE7953,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = 6, .pm_i2c_scl = 7, .pm_i2c_irq = 19,
        .ntc_gpio = 4,
    },
    [HW_I4_GEN4] = {
        .type = HW_I4_GEN4, .name = "Shelly i4 Gen4",
        .relay_gpio = -1, .relay2_gpio = -1,
        .switch_gpio = 10, .switch2_gpio = 7,
        .switch3_gpio = 6, .switch4_gpio = 5, .button_gpio = 4,
        .led_gpio = 11, .led_active_high = false,
        .has_addon = true, .addon_digital_gpio = -1,
        .has_pm = false, .pm_type = PM_NONE,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = -1,
    },
    [HW_1L_GEN4] = {
        /* Relays sit behind the STM32 (STES UART1 RX=GPIO10 TX=GPIO1, BOOT0
         * GPIO5, RESET GPIO4); see stes.c. */
        .type = HW_1L_GEN4, .name = "Shelly 1L Gen4",
        .relay_gpio = -1, .relay2_gpio = -1,
        .switch_gpio = 6, .switch2_gpio = 3, .button_gpio = 7,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 9, .led_active_high = false,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = false, .pm_type = PM_NONE,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = -1, .stes_relays = 1,
    },
    [HW_2L_GEN4] = {
        .type = HW_2L_GEN4, .name = "Shelly 2L Gen4",
        .relay_gpio = -1, .relay2_gpio = -1,
        .switch_gpio = 6, .switch2_gpio = 3, .button_gpio = 7,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 9, .led_active_high = false,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = false, .pm_type = PM_NONE,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = -1, .stes_relays = 2,
    },
    [HW_1PM_MINI_GEN4] = {
        .type = HW_1PM_MINI_GEN4, .name = "Shelly 1PM Mini Gen4",
        .relay_gpio = 10, .relay2_gpio = -1,
        .switch_gpio = 12, .switch2_gpio = -1, .button_gpio = 22,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 5, .led_active_high = false,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = true, .pm_type = PM_BL0942,
        .pm_uart_tx = 20, .pm_uart_rx = 19,
        .pm_uref = 14553.25051f, .pm_iref = 255278.38517f,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = 4,
    },
    [HW_EM_MINI_GEN4] = {
        .type = HW_EM_MINI_GEN4, .name = "Shelly EM Mini Gen4",
        .relay_gpio = -1, .relay2_gpio = -1,
        .switch_gpio = -1, .switch2_gpio = -1, .button_gpio = 22,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 5, .led_active_high = false,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = true, .pm_type = PM_BL0942,
        .pm_uart_tx = 20, .pm_uart_rx = 19,
        .pm_uref = 14491.65075f, .pm_iref = 251625.18057f,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = 4,
    },
    [HW_PLUG_US_GEN4] = {
        .type = HW_PLUG_US_GEN4, .name = "Shelly Plug US Gen4",
        .relay_gpio = 4, .relay2_gpio = -1,
        .switch_gpio = -1, .switch2_gpio = -1, .button_gpio = 7,
        .switch3_gpio = -1, .switch4_gpio = -1,
        .led_gpio = 6, .led_active_high = true, .led_ws2812_count = 12,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = true, .pm_type = PM_BL0942,
        .pm_uart_tx = 18, .pm_uart_rx = 19,
        .pm_uref = 25169.82830f, .pm_iref = 248840.32040f,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .ntc_gpio = -1,
    },
    [HW_POWER_STRIP_GEN4] = {
        /* Button 1 is the onboard button (6x click, 30 s factory reset); buttons
         * 2-4 are read as SW2-SW4. */
        .type = HW_POWER_STRIP_GEN4, .name = "Shelly Power Strip 4 Gen4",
        .relay_gpio = 4, .relay2_gpio = 2,
        .four_relays = true, .relay3_gpio = 3, .relay4_gpio = 1,
        .switch_gpio = -1, .switch2_gpio = 22, .button_gpio = 20,
        .switch3_gpio = 23, .switch4_gpio = 21, .switches_active_low = true,
        .led_gpio = 18, .led_active_high = true, .led_ws2812_count = 12, .led_ring_group = 3,
        .has_addon = false, .addon_digital_gpio = -1,
        .has_pm = true, .pm_type = PM_STRIP_SPI,
        .pm_uart_tx = -1, .pm_uart_rx = -1,
        .pm_i2c_sda = -1, .pm_i2c_scl = -1, .pm_i2c_irq = -1,
        .pm_spi_sclk = 13, .pm_spi_mosi = 11, .pm_spi_miso = 12,
        .pm_spi_cs0 = 15, .pm_spi_cs1 = 10, .pm_enable_gpio = 19,
        .ntc_gpio = 0, .ntc_beta = 3950.0f,
    },
};

static const hw_profile_t *s_active = &s_profiles[HW_1_GEN4];

const hw_profile_t *hw_profile_for(hw_device_type_t type)
{
    if ((int)type < 0 || (int)type >= HW_TYPE_COUNT) return &s_profiles[HW_1_GEN4];
    return &s_profiles[type];
}

void hw_config_init(void)
{
    uint8_t v = HW_TYPE_COUNT;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, NVS_KEY, &v);
        nvs_close(h);
    }
    if (v >= HW_TYPE_COUNT) {
        /* Nothing selected (fresh install or factory reset): take the model
         * from the factory partition, which a factory reset never erases. */
        char model[48];
        hw_device_type_t t;
        if (stock_fw_read_model(model, sizeof(model)) == ESP_OK &&
            stock_fw_type_for_model(model, &t)) {
            v = (uint8_t)t;
            ESP_LOGI(TAG, "no device type stored, factory model %s -> %s",
                     model, s_profiles[v].name);
        } else {
            v = HW_1_GEN4;
            ESP_LOGW(TAG, "no device type stored and factory model unknown, using %s",
                     s_profiles[v].name);
        }
    }
    s_active = &s_profiles[v];
    ESP_LOGI(TAG, "device type = %d (%s): relay=GPIO%d switch=GPIO%d button=GPIO%d led=GPIO%d addon=%d pm=%d ntc=GPIO%d",
             s_active->type, s_active->name, s_active->relay_gpio, s_active->switch_gpio,
             s_active->button_gpio, s_active->led_gpio, s_active->has_addon, s_active->has_pm,
             s_active->ntc_gpio);
}

const hw_profile_t *hw_profile(void)
{
    return s_active;
}

esp_err_t hw_device_type_set(hw_device_type_t type)
{
    if ((int)type < 0 || (int)type >= HW_TYPE_COUNT) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, NVS_KEY, (uint8_t)type);
    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "device type saved: %d (%s)", type, s_profiles[type].name);
    return err;
}

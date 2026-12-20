#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Runtime hardware profile.
 *
 * The Gen4 line shares one ESP32-C6 module (ESP-Shelly-C68F) but wires the
 * relay, wall-switch input, onboard button and status LED to different GPIOs
 * per device. The pin assignments are recovered from the official Shelly
 * stock firmware images (2.0.0) by disassembly — see hw_config.c for the
 * full table and STOCK_GPIO.md for how each field was proven.
 *
 * The active profile is chosen at runtime (stored in NVS, selectable on the
 * management dashboard) instead of compile time, so one firmware image serves
 * every supported device. Changing it only remaps GPIOs — our Matter data
 * model is a generic switch/relay, so no re-commissioning is required.
 */
typedef enum {
    HW_1_GEN4      = 0,   /* Shelly 1 Gen4 (full size, Add-on connector) */
    HW_1_MINI_GEN4 = 1,   /* Shelly 1 Mini Gen4 */
    HW_1PM_GEN4    = 2,   /* Shelly 1PM Gen4 (BL0942 power meter) */
    HW_2PM_GEN4    = 3,   /* Shelly Plus 2PM Gen4 (2 relays, ADE7953 dual meter) */
    HW_I4_GEN4     = 4,   /* Shelly i4 Gen4 (no relay, 4 switch inputs) */
    HW_1L_GEN4     = 5,   /* Shelly 1L Gen4 (latching relay via STM32) */
    HW_2L_GEN4     = 6,   /* Shelly 2L Gen4 (2 latching relays via STM32) */
    HW_1PM_MINI_GEN4 = 7, /* Shelly 1PM Mini Gen4 (BL0942 power meter) */
    HW_EM_MINI_GEN4  = 8, /* Shelly EM Mini Gen4 (no relay, BL0942 with CT clamp) */
    HW_PLUG_US_GEN4  = 9, /* Shelly Plug US Gen4 (BL0942, WS2812 LED ring) */
    HW_POWER_STRIP_GEN4 = 10, /* Shelly Power Strip 4 Gen4 (4 relays, 2 meter ICs on SPI, WS2812 ring) */
    HW_TYPE_COUNT
} hw_device_type_t;

/* Power-meter IC fitted to the device. */
typedef enum {
    PM_NONE    = 0,
    PM_BL0942  = 1,   /* single-channel, UART (1PM Gen4) */
    PM_ADE7953 = 2,   /* dual-channel, I2C (2PM Gen4) */
    PM_STRIP_SPI = 3, /* two meter ICs on SPI (Power Strip 4 Gen4): ADE7953 (EU),
                       * one channel per outlet, or BL0973 (US), registers logged only */
} pm_kind_t;

#define HW_MAX_RELAYS   4
#define HW_MAX_SWITCHES 4

/* Shelly Plus Add-on pins. The J6 header is the same on every model with an
 * Add-on: 1-Wire TX/RX and Analog IN are fixed ESP32-C6 pins (GPIO16/17 are
 * also UART0 TX/RX); only Digital IN moves and lives in the profile. */
#define ADDON_ONEWIRE_TX_GPIO  9
#define ADDON_ONEWIRE_RX_GPIO  16
#define ADDON_ANALOG_GPIO      17

typedef struct {
    hw_device_type_t type;
    const char *name;        /* human-readable, for dashboard/logs */
    /* Relays 1..n on GPIOs, -1 for unused entries (none on the i4/EM Mini).
     * Latching relays behind the STM32 (1L/2L) use stes_relays instead. */
    int relay_gpio[HW_MAX_RELAYS];
    int stes_relays;
    /* Switch inputs SW1..SW4 (-1 = none). Lua input.sw(n), input.button_id()
     * "sw<n>" and the dashboard all use this numbering. */
    int switch_gpio[HW_MAX_SWITCHES];
    bool switches_active_low; /* local buttons to GND with pull-up, not mains-referenced inputs */
    /* Onboard button (active-low, pull-up). -1 = none: SW1 takes its role
     * (30 s factory reset), as on the Power Strip. */
    int button_gpio;
    int led_gpio;            /* status LED (-1 = none) */
    bool led_active_high;
    int led_ws2812_count;    /* >0: led_gpio drives this many WS2812 LEDs instead of a plain LED */
    int led_ring_group;      /* >0: the ring shows relay n on LEDs n*group .. n*group+group-1 */
    bool has_addon;          /* Shelly Plus Add-on inputs (1-Wire/digital/analog) */
    int addon_digital_gpio;  /* Add-on Digital IN (-1 = none); differs per model */
    pm_kind_t pm_type;       /* which meter IC (PM_NONE = no meter) */
    int pm_uart_tx;          /* BL0942 UART TX (PM_BL0942) */
    int pm_uart_rx;          /* BL0942 UART RX (PM_BL0942) */
    float pm_uref, pm_iref;  /* meter counts per volt / per amp (BL0942: 0 = reference-design
                              * default; PM_STRIP_SPI: ADE7953 on the EU strip) */
    int pm_i2c_sda;          /* ADE7953 I2C SDA (PM_ADE7953) */
    int pm_i2c_scl;          /* ADE7953 I2C SCL (PM_ADE7953) */
    int pm_i2c_irq;          /* ADE7953 IRQ (-1 = unused) */
    int pm_spi_sclk, pm_spi_mosi, pm_spi_miso; /* PM_STRIP_SPI bus */
    int pm_spi_cs0, pm_spi_cs1;                /* PM_STRIP_SPI chip selects (meter 0, 1) */
    int pm_enable_gpio;      /* PM_STRIP_SPI: driven high before the meters start */
    int ntc_gpio;            /* onboard NTC ADC pin (-1 = none) */
    float ntc_beta;          /* NTC B value, 0 = 3350 */
} hw_profile_t;

/* Load the active device type from NVS and select the matching profile.
 * Call once early in app_main, before any driver init. When nothing valid is
 * stored, the type follows the factory model in the `shelly` partition, and
 * HW_1_GEN4 when that model is missing or unknown. */
void hw_config_init(void);

/* The active profile (valid after hw_config_init). */
const hw_profile_t *hw_profile(void);

/* Persist a new device type to NVS. Caller reboots afterwards so the new
 * profile takes effect. */
esp_err_t hw_device_type_set(hw_device_type_t type);

/* Profile table lookup for a given type (for the dashboard listing). */
const hw_profile_t *hw_profile_for(hw_device_type_t type);

/* Number of relay channels of a profile (GPIO or STES). */
int hw_relay_count(const hw_profile_t *p);

#ifdef __cplusplus
}
#endif

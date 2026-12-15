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
    PM_STRIP_SPI = 3, /* two meter ICs on SPI (Power Strip 4 Gen4): ADE7953 (EU) or
                       * BL0973 (US); probe only, registers are logged */
} pm_kind_t;

typedef struct {
    hw_device_type_t type;
    const char *name;        /* human-readable, for dashboard/logs */
    int relay_gpio;          /* -1 = no relay (i4) */
    int relay2_gpio;         /* 2nd relay (-1 = none, e.g. 2PM) */
    bool four_relays;        /* relay3_gpio/relay4_gpio are valid (Power Strip) */
    int relay3_gpio, relay4_gpio;
    int switch_gpio;         /* wall-switch / pushbutton input */
    int switch2_gpio;        /* 2nd wall-switch input (-1 = none) */
    int switch3_gpio;        /* 3rd switch input (-1 = none, i4 only) */
    int switch4_gpio;        /* 4th switch input (-1 = none, i4 only) */
    bool switches_active_low; /* switch inputs are local buttons to GND (pull-up), not 230 V inputs */
    int button_gpio;         /* onboard pair button (active-low) */
    int led_gpio;            /* status LED (-1 = none) */
    bool led_active_high;
    int led_ws2812_count;    /* >0: led_gpio drives this many WS2812 LEDs instead of a plain LED */
    int led_ring_group;      /* >0: the ring shows relay n on LEDs n*group .. n*group+group-1 */
    bool has_addon;          /* Shelly Plus Add-on inputs (1-Wire/digital/analog) */
    int addon_digital_gpio;  /* Add-on Digital IN (-1 = none); differs per model */
    bool has_pm;             /* any power meter present (pm_type != PM_NONE) */
    pm_kind_t pm_type;       /* which meter IC */
    int pm_uart_tx;          /* BL0942 UART TX (PM_BL0942) */
    int pm_uart_rx;          /* BL0942 UART RX (PM_BL0942) */
    float pm_uref, pm_iref;  /* BL0942 voltage/current scaling, 0 = reference-design default */
    int pm_i2c_sda;          /* ADE7953 I2C SDA (PM_ADE7953) */
    int pm_i2c_scl;          /* ADE7953 I2C SCL (PM_ADE7953) */
    int pm_i2c_irq;          /* ADE7953 IRQ (-1 = unused) */
    int pm_spi_sclk, pm_spi_mosi, pm_spi_miso; /* PM_STRIP_SPI bus */
    int pm_spi_cs0, pm_spi_cs1;                /* PM_STRIP_SPI chip selects (meter 0, 1) */
    int pm_enable_gpio;      /* PM_STRIP_SPI: driven high before the meters start */
    int ntc_gpio;            /* onboard NTC ADC pin (-1 = none) */
    float ntc_beta;          /* NTC B value, 0 = 3350 */
    int stes_relays;         /* latching relays behind the STM32 on the STES UART (1L/2L), 0 = none */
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

#ifdef __cplusplus
}
#endif

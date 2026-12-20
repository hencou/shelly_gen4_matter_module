/*
 * Power Strip 4 Gen4 meters.
 *
 * Two meter ICs share one SPI bus (chip select per IC). The EU model
 * (S4PL-00416EU) carries two ADE7953s, the US model (S4PL-00415US) two BL0973s.
 * Like the stock firmware, the driver probes for an ADE7953 first (SPI mode 3,
 * 1 MHz, VERSION register) and falls back to the BL0973 (SPI mode 1, 700 kHz).
 *
 * ADE7953 (EU): each chip measures two outlets (channel A and B). Readings are
 * scaled with the profile's fixed counts-per-volt / counts-per-amp (pm_uref /
 * pm_iref) and reported per outlet. The stock firmware calibrates every strip
 * in the factory; those per-device values are not used yet, so readings can be
 * off by a few percent.
 *
 * BL0973 (US): probe only. The raw registers are logged; nothing is scaled or
 * reported over Matter until the register map is confirmed on hardware.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "power_meter.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STRIP_OUTLETS 4

/* Invoked once per poll for every metered outlet (0-based). */
typedef void (*strip_meter_cb_t)(int outlet, const power_meter_reading_t *r);

/* Number of outlets that get a Matter power endpoint: 4 on the EU model,
 * 0 on the US model (BL0973, probe only) or when the factory model cannot be
 * read. Uses the factory model, so it is valid before strip_meter_init(). */
int strip_meter_outlets(void);

/* Start the meters on the active profile's PM_STRIP_SPI pins. */
esp_err_t strip_meter_init(strip_meter_cb_t cb);

/* Latest reading for an outlet (0-based). False when there is none yet. */
bool strip_meter_get(int outlet, power_meter_reading_t *out);

/* One-line summary of the latest readings for the dashboard. */
void strip_meter_status(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

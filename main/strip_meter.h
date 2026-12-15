/*
 * Power Strip 4 Gen4 meter probe.
 *
 * Two meter ICs share one SPI bus (chip select per IC). The EU model
 * (S4PL-00416EU) carries two ADE7953s, the US model (S4PL-00415US) two BL0973s.
 * Like the stock firmware, the driver probes for an ADE7953 first (SPI mode 3,
 * 1 MHz, VERSION register) and falls back to the BL0973 (SPI mode 1, 700 kHz).
 *
 * Probe only: the raw registers are logged and shown on the dashboard. Nothing
 * is scaled or reported over Matter until the outlet mapping and calibration
 * are confirmed on hardware.
 */
#pragma once

#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the probe on the active profile's PM_STRIP_SPI pins. */
esp_err_t strip_meter_init(void);

/* One-line summary of the latest readings for the dashboard. */
void strip_meter_status(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

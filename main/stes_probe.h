#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Shelly 1L/2L Gen4: talk to the relay STM32 over the STES UART in read-only
 * mode and log every frame, to verify the protocol in STES.md on a device.
 * Never sends the relay ON/OFF commands and never touches BOOT0/RESET. */
void stes_probe_start(void);

#ifdef __cplusplus
}
#endif

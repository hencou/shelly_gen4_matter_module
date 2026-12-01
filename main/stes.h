#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shelly 1L/2L Gen4: the latching relays are switched by an STM32 over the
 * STES UART (see STES.md). Starts the UART task, which performs the handshake
 * and then keeps each relay at its requested state. Never drives the STM
 * BOOT0/RESET lines. */
void stes_init(int relay_count);

/* Request a relay state; applied asynchronously (after the handshake). */
void stes_relay_set(int ch, bool on);

#ifdef __cplusplus
}
#endif

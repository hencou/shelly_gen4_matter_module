#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Timings */
#define LONG_PRESS_MS       CONFIG_LONG_PRESS_MS
#define OCC_DEBOUNCE_MS     CONFIG_OCC_DEBOUNCE_MS
#define TEMP_REPORT_INT_S   CONFIG_TEMP_REPORT_INTERVAL_S
/* 6x click = temporary WiFi (universal on all 3 inputs): WiFi station next to
 * Thread for 10 minutes, no reboot, falling back to a SoftAP when there is
 * nothing to join; same action as the button on the management page
 * (wifi_coex_start). */
#define MODE_TOGGLE_CLICKS      6
#define MODE_TOGGLE_WINDOW_MS   2500
/* Holding the onboard button (or SW1 on a model without one) this long
 * triggers a factory reset: same path as the
 * management page (flag in NVS, reboot, wipe before Matter/Thread start). */
#define FACTORY_RESET_HOLD_MS   30000
/* Double-click detection: after a short press release, wait this long
 * for a second press before dispatching SHORT_PRESS. */
#define DOUBLE_CLICK_WINDOW_MS  400
/* Default color temperature (2700 K = ~370 mireds) sent on double-press. */
#define DEFAULT_COLOR_TEMP_MIREDS  370

/* Logical input source identifiers.
 * All inputs share the same gesture handling (see on_button_event in
 * app_main.cpp):
 *   - SHORT_PRESS       -> Matter Toggle to bound devices (momentary)
 *   - DOUBLE_PRESS      -> Matter ColorControl MoveToColorTemperature (2700K default)
 *   - LONG_PRESS_START  -> Matter LevelControl MoveWithOnOff (dim, turns on lamp if off)
 *   - LONG_PRESS_STOP   -> Matter LevelControl Stop
 *   - SHORT_LONG_START  -> Matter ColorControl MoveColorTemperature (warm/cool)
 *   - SHORT_LONG_STOP   -> Matter ColorControl StopMoveStep
 *   - CONTACT_CLOSED    -> Matter On to state-follow bound devices
 *   - CONTACT_OPEN      -> Matter Off to state-follow bound devices
 *   - 6x click          -> WiFi next to Thread for 10 min (no reboot)
 *
 * GPIOs and polarity come from the active hardware profile (hw_config.c).
 * Lua sees these as input.button_id() "sw1".."sw4", "digital" and "btn".
 */
typedef enum {
    INPUT_SW1 = 0,        /* switch inputs SW1..SW4 (hw_profile()->switch_gpio[]) */
    INPUT_SW2,
    INPUT_SW3,
    INPUT_SW4,
    INPUT_DIGITAL,        /* Add-on Digital IN: active-low with pull-up */
    INPUT_BTN,            /* onboard button: active-low with pull-up */
    INPUT_COUNT
} input_id_t;

#ifdef __cplusplus
}
#endif

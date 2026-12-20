#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "app_config.h"
#include "button.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Lua scripting engine for configurable Matter endpoints.
 *
 * Each "slot" represents one Matter endpoint with an associated Lua script.
 * The script determines the endpoint's behavior based on hardware inputs.
 *
 * Configuration is stored in NVS and loaded at boot. Scripts can be edited
 * via the management web interface.
 */

#define SCRIPT_MAX_SLOTS    8
#define SCRIPT_MAX_SIZE     4000   /* max bytes per script incl. NUL (NVS string limit) */
#define SCRIPT_NAME_LEN     32

/* Endpoint types that can be created dynamically. The numbers are stored in
 * NVS and in backups, so they never change; LEGACY values are only read from
 * configurations of 1.7.4 and older and converted by script_slot_migrate(). */
typedef enum {
    SLOT_TYPE_NONE                    = 0,
    SLOT_TYPE_ONOFF_TOGGLE            = 1,  /* OnOff + LevelControl + ColorControl Client */
    SLOT_TYPE_ONOFF_STATE             = 2,  /* OnOff Client — sends On/Off following input state */
    SLOT_TYPE_LEGACY_DIMMER           = 3,  /* -> ONOFF_TOGGLE */
    SLOT_TYPE_OCCUPANCY               = 4,  /* OccupancySensing Server */
    SLOT_TYPE_ILLUMINANCE             = 5,  /* IlluminanceMeasurement Server */
    SLOT_TYPE_TEMPERATURE             = 6,  /* TemperatureMeasurement Server */
    SLOT_TYPE_RELAY                   = 7,  /* OnOff Light Server — relay `channel` */
    SLOT_TYPE_LEGACY_RELAY2           = 8,  /* -> RELAY channel 2 */
    SLOT_TYPE_CONTACT                 = 9,  /* BooleanState Server */
    SLOT_TYPE_POWER                   = 10, /* ElectricalPowerMeasurement Server, values from Lua */
    SLOT_TYPE_GENERIC_SWITCH          = 11, /* Switch Server (momentary) + OnOff/Level/Color Client */
    SLOT_TYPE_GENERIC_SWITCH_LATCHING = 12, /* Switch Server (latching) + OnOff/Level/Color Client */
    SLOT_TYPE_GENERIC_SWITCH_ROCKER   = 13, /* Switch Server (momentary), each rocker flip is one press */
    SLOT_TYPE_LEGACY_RELAY3           = 14, /* -> RELAY channel 3 */
    SLOT_TYPE_LEGACY_RELAY4           = 15, /* -> RELAY channel 4 */
} script_slot_type_t;

/* Script execution trigger */
typedef enum {
    TRIGGER_PERIODIC = 0,         /* run every N ms */
    TRIGGER_INPUT_CHANGE,         /* run on any input state change */
    TRIGGER_BUTTON_EVENT,         /* run on button press/release events */
} script_trigger_t;

/* Slot configuration (persisted in NVS) */
typedef struct {
    script_slot_type_t type;
    script_trigger_t trigger;
    uint16_t period_ms;           /* for TRIGGER_PERIODIC */
    uint8_t channel;              /* relay channel, 0-based (SLOT_TYPE_RELAY) */
    char name[SCRIPT_NAME_LEN];   /* user-friendly name */
    char script[SCRIPT_MAX_SIZE]; /* Lua source code */
} script_slot_config_t;

/* Convert a 1.7.4-or-older slot type to the current one (Dimmer -> Toggle,
 * Relay 2/3/4 -> Relay with channel). Returns true when it changed. */
bool script_slot_migrate(script_slot_type_t *type, uint8_t *channel);

/* Load only slot types and relay channels from NVS (lightweight, call BEFORE
 * matter_start), converting and saving old slot types on the way.
 * Fills types[] with SLOT_TYPE_NONE for unconfigured slots. */
esp_err_t script_engine_load_slot_types(script_slot_type_t *types, uint8_t *channels,
                                        uint8_t max_slots);

/* Initialize the script engine (call after matter_start) */
esp_err_t script_engine_init(void);

/* Load all slot configs from NVS and start scripts */
esp_err_t script_engine_start(void);

/* Free the Lua runtimes (one per configured slot, tens of kB together) so the
 * WiFi driver can be initialised on a node that has its endpoints configured.
 * Endpoints, their last reported values and the slot configs stay; only script
 * execution pauses. Blocks until the script task has applied it. */
esp_err_t script_engine_suspend(void);

/* Recompile every configured slot and continue executing. */
esp_err_t script_engine_resume(void);

/* Get slot configuration (for web interface) */
esp_err_t script_slot_get(uint8_t slot, script_slot_config_t *cfg);

/* Save slot configuration to NVS and restart the script */
esp_err_t script_slot_set(uint8_t slot, const script_slot_config_t *cfg);

/* Clear a slot (remove endpoint, stop script) */
esp_err_t script_slot_clear(uint8_t slot);

/* Feed a button event into the script engine (called from button ISR callback) */
void script_engine_button_event(input_id_t input, button_event_t evt);

/* Feed sensor data into the script engine */
void script_engine_temperature_update(int16_t centi_c);
void script_engine_occupancy_update(bool occupied);
void script_engine_analog_update(uint8_t duty_pct);

/* Get endpoint ID for a slot (0 if not active) */
uint16_t script_engine_get_endpoint(uint8_t slot);

/* Get number of active slots */
uint8_t script_engine_active_slots(void);

#ifdef __cplusplus
}
#endif

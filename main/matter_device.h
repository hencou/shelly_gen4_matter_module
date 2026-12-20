#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "script_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start the Matter stack with dynamic endpoints based on script slot configs.
 * Each non-NONE slot type creates a corresponding Matter endpoint.
 *
 * @param slot_types     Array of slot types (SCRIPT_MAX_SLOTS elements)
 * @param slot_channels  Relay channel (0-based) per slot, used by SLOT_TYPE_RELAY
 * @param num_slots      Number of elements in both arrays
 */
esp_err_t matter_start(const script_slot_type_t *slot_types, const uint8_t *slot_channels,
                       uint8_t num_slots);

/**
 * Get the Matter endpoint ID assigned to a script slot.
 * Returns 0 if the slot has no endpoint (type == NONE).
 */
uint16_t matter_get_slot_endpoint(uint8_t slot);

/* Command emit to bound nodes/groups (via Binding cluster). */
void matter_send_onoff_toggle(uint16_t local_endpoint_id);
void matter_send_onoff_on(uint16_t local_endpoint_id);
void matter_send_onoff_off(uint16_t local_endpoint_id);
void matter_send_level_move(uint16_t local_endpoint_id, bool up, uint8_t rate);
void matter_send_level_move_to_level(uint16_t local_endpoint_id, uint8_t level, uint16_t transition_ds);
void matter_send_level_stop(uint16_t local_endpoint_id);
void matter_send_color_temp_set(uint16_t local_endpoint_id, uint16_t mireds);
void matter_send_color_temp_move(uint16_t local_endpoint_id, bool warmer, uint16_t rate);
void matter_send_color_temp_stop(uint16_t local_endpoint_id);

/* Sensor attribute updates for Matter server clusters.
 * These iterate all dynamic endpoints to find matching types. */
void matter_update_temperature(int16_t centi_c);
void matter_update_occupancy(bool occupied);
/* Report illuminance in lux; encoded to Matter MeasuredValue internally. */
void matter_update_illuminance(float lux);

/* Same updates scoped to one endpoint, for a Lua slot that owns its endpoint.
 * No-op when endpoint_id is 0. */
void matter_update_temperature_ep(uint16_t endpoint_id, int16_t centi_c);
void matter_update_occupancy_ep(uint16_t endpoint_id, bool occupied);
void matter_update_illuminance_ep(uint16_t endpoint_id, float lux);

/* Set a Contact/BooleanState server endpoint (per-slot endpoint id). */
void matter_update_boolean_state(uint16_t endpoint_id, bool state);

/* Switch-cluster event sequences on a Generic Switch endpoint. */
typedef enum {
    MATTER_SWITCH_PRESS = 0,   /* InitialPress/ShortRelease per press, then MultiPressComplete(count) */
    MATTER_SWITCH_LONG_START,  /* InitialPress + LongPress */
    MATTER_SWITCH_LONG_STOP,   /* LongRelease */
    MATTER_SWITCH_LATCH,       /* SwitchLatched(count = new position 0/1), latching endpoint */
} matter_switch_evt_t;

/* Emit a Switch event sequence and update CurrentPosition. count = number of
 * presses (MATTER_SWITCH_PRESS, 1..2) or the new position (MATTER_SWITCH_LATCH). */
esp_err_t matter_switch_event(uint16_t endpoint_id, matter_switch_evt_t evt, uint8_t count);

/* Update an Electrical Power Measurement endpoint. ch 0 = 1PM/2PM channel A,
 * ch 1 = 2PM channel B, ch 0-3 = Power Strip outlets 1-4. No-op when that
 * endpoint was not created.
 * Units: volts, amperes, watts, hertz — scaled to the Matter mV/mA/mW/mHz
 * representation internally. */
void matter_update_power_ch(int ch, float voltage_v, float current_a,
                            float power_w, float frequency_hz);

/* Channel-0 convenience wrapper (1PM Gen4). */
void matter_update_power(float voltage_v, float current_a,
                         float power_w, float frequency_hz);

/* Update a Lua-driven SLOT_TYPE_POWER endpoint (per-slot endpoint id).
 * Same units/scaling as matter_update_power_ch. No-op when endpoint_id is 0. */
void matter_update_power_ep(uint16_t endpoint_id, float voltage_v, float current_a,
                            float power_w, float frequency_hz);

/* Update relay OnOff attribute (report to HA). ch = 0-based relay channel. */
void matter_update_relay_onoff(int ch, bool on);

/* Start the Thread connectivity watchdog. Recovers a node that gets stuck
 * DETACHED (unreachable over Thread) without a manual reboot: soft-toggles the
 * Thread interface after ~2 min, reboots after ~5 min. No-op while runtime
 * WiFi mode is active (Thread is then intentionally off). */
void matter_thread_watchdog_start(void);

/* Start the fallback SRP server controller on the Thread mesh.
 * Runs an SRP server (DNS-SD service discovery) only while no real border
 * router is present, so local device-to-device bindings keep working during a
 * TBR/HA outage. Yields to any border router the moment one appears — a BR has
 * the LAN advertising proxy this node lacks, and hogging the SRP anycast role
 * would otherwise hide the whole mesh from off-mesh controllers. */
esp_err_t matter_srp_server_start(void);

/* Pause/resume the SRP fallback controller. Only Routers/Leaders may run the
 * fallback server, so it has to stand down while the node gives up its router
 * role for WiFi coexistence. Pausing also disables the server itself, so a
 * peer can take over the election in the meantime. No-op when the controller
 * was never started. */
esp_err_t matter_srp_fallback_pause(bool pause);

/* Router eligibility. Espressif documents Wi-Fi STA + Thread *router* as
 * unstable on the single shared ESP32-C6 radio and only Wi-Fi STA + Thread end
 * device as supported, so temporary WiFi drops the router role. A Router
 * downgrades to Child on false; the node stays attached either way. */
esp_err_t matter_thread_router_eligible_set(bool eligible);

/* Rx-on-when-idle of the Thread child. A SoftAP has no way to buffer frames
 * for a radio that is off channel, so an 802.15.4 stack that keeps receiving
 * all the time starves it: clients associate but their DHCP and IP traffic is
 * lost. Turning rx-off-when-idle on makes the node a sleepy child that only
 * wakes to poll its parent, which frees the radio for the SoftAP while Thread
 * stays attached (at the cost of poll-period latency). Requires the router role
 * to be given up first, and gives up the FTD role for the duration: OpenThread
 * refuses rx-off-when-idle on a full Thread device. Full network data is kept
 * in either mode, so on-mesh routes stay usable. */
esp_err_t matter_thread_sleepy_set(bool sleepy, uint32_t poll_period_ms);

/* Bring the Thread interface up or down at runtime. Last resort for the SoftAP
 * window: without an 802.15.4 stack that yields the radio the AP cannot serve
 * its clients, and an unreachable module is worse than a Thread outage that
 * ends with the window. */
esp_err_t matter_thread_enabled_set(bool enabled);

/* True while the Thread interface is up (attached or trying to attach). */
bool matter_thread_is_enabled(void);

/* True once the device is part of at least one Matter fabric. */
bool matter_is_commissioned(void);

/* Shut CHIPoBLE down and hand the NimBLE host and BLE controller memory back
 * to the heap. An uncommissioned device keeps BLE running for pairing, and next
 * to it, Matter and the WiFi driver only ~3 kB of heap is left: the station
 * gets a DHCP lease but TCP sends fail with EAGAIN and the dashboard never
 * loads. Waits up to timeout_ms for the memory to be released. BLE cannot come
 * back without a reboot (CONFIG_USE_BLE_ONLY_FOR_COMMISSIONING releases its
 * memory for good). */
esp_err_t matter_ble_release(uint32_t timeout_ms);

/* Spike: log the device's Thread unicast IPv6 addresses (OMR / mesh-local /
 * link-local) so the management page can be reached over IPv6/Thread from a
 * browser. matter_thread_addr_log_start() also re-logs every 15 s (the OMR
 * address only appears once a border router hands out its prefix). */
void matter_log_thread_addrs(void);
void matter_thread_addr_log_start(void);

/* Advertise the management page as an _http._tcp service (port 80) so it is
 * discoverable over the LAN via mDNS. Registration goes through CHIP's managed
 * SRP path (ThreadStackMgr().AddSrpService) — the same entry point CHIP uses
 * for its own services — so it shares CHIP's SRP host and does not collide
 * ("RRset duplicated"). CHIP's advertise cycle drops services it did not
 * re-add, so this is re-invoked periodically (cheap no-op once registered).
 * The OMR IPv6 address is still logged as a direct fallback. */
void matter_srp_advertise_httpd(void);

/* Give the SRP host name and its services back to the SRP server, key lease
 * included. Call this before a reset wipes the SRP client key: the server keeps
 * the old registration for the whole key lease otherwise, and rejects the same
 * host name under the new key with "domain name or RRset is duplicated".
 * Blocks until the server confirms or timeout_ms passes. */
esp_err_t matter_srp_deregister(uint32_t timeout_ms);

/* Factory reset → wipes Matter NVS, leaves the fabric, reboot. */
void matter_factory_reset(void);

/* Commission mode → delete all commissioned fabrics via the CHIP FabricTable
 * API (partition-agnostic). Keeps scripts + WiFi config. Caller reboots after. */
void matter_delete_all_fabrics(void);

/* Diagnostics: dump the commissioned fabrics (index, compressed fabric ID,
 * node ID, vendor, label). Returns the number of fabrics. */
int matter_fabric_dump(char *buf, size_t buf_len);

/* Diagnostics: dump the current CHIP Binding table into a human-readable
 * string. Returns the number of entries found. */
int matter_binding_dump(char *buf, size_t buf_len);

/* Reachability keepalive for unicast bindings. Periodically reads one cheap
 * attribute from every bound peer, so a session whose cached IPv6 address went
 * stale is thrown away in the background instead of costing the next button
 * press an invoke timeout. Interval in seconds, 0 disables it. */
uint32_t matter_keepalive_interval_get(void);
esp_err_t matter_keepalive_interval_set(uint32_t seconds);

#ifdef __cplusplus
}
#endif

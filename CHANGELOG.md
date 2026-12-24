# Changelog

All notable changes to the Shelly Gen4 Matter Module firmware. Downloads for
every version are on the [Releases page](https://github.com/hencou/shelly_gen4_matter_module/releases).
The Matter `SoftwareVersion` is bumped with every release so controllers offer
the update over Matter OTA.

## Unreleased

- **Shelly 1 Gen4 UL (`S4SW-001X15UL`):** confirmed working by a community user
  with the 1 Gen4 profile. The model ID is now listed, so it is recognised
  explicitly instead of through the fallback to the Shelly 1 Gen4.
- **Electrical Power Measurement on esp-matter 1.6.1:** the power endpoints
  (built-in meters and the Lua `Power` slot) have device type and clusters again
  and report their values through a cluster delegate. Values are reported when
  they change by at least 0.5 W, 0.5 V, 10 mA or 0.1 Hz. Re-interview the device
  in your controller to get the sensors.

## 1.7.5 — 2026-12-15

Cleanup release: one naming scheme for inputs, relays and Lua units. Slots,
endpoint IDs, settings and backups from 1.7.4 are converted automatically, so
pairings and bindings stay. **Some Lua scripts need a one-line edit**; the log
shows `slot N: check the script: ...` at boot for each one.

- **Lua changes (scripts are not rewritten):**
  - `input.button_id()` returns a name: `"sw1"`–`"sw4"`, `"digital"` (Add-on
    Digital IN) or `"btn"` (onboard button) instead of 0–5. `id == 0` becomes
    `id == "sw1"`, `id == 1` becomes `id == "digital"`, `id == 2` becomes
    `id == "btn"`, `3`–`5` become `"sw2"`–`"sw4"`.
  - `endpoint.set("temperature", celsius)` replaces
    `endpoint.set("measured_value", centi)`:
    `endpoint.set("temperature", input.temperature())`.
  - `color_temp_set` takes `{kelvin=K}` only (`{mireds=370}` = `{kelvin=2700}`).
  - `endpoint.set("contact", b)` replaces `endpoint.set("state", b)`.
  - `input.btn()` replaces `input.device_btn()`; `output.relay()` is gone, use
    `output.relay_set()`.
  - `input.sw(n)` and `input.digital()` return the logical state (`true` =
    pressed / closed) instead of the raw pin level, `nil` when the model lacks
    the input.
  - `endpoint.set("on_off")` updates the slot's own relay channel instead of
    always relay 1.
- **One Relay slot type with a channel.** Relay 2, 3 and 4 slots become Relay
  with channel 2, 3 or 4 (same endpoint ID). The dashboard only offers the
  channels the model has.
- **Bench mode is replaced by two settings:** *UART console* (Add-on sensor
  tasks off so GPIO16/17 stay with UART0) and *SW inputs with pull-up* (for a
  module on a 3.3 V bench). A unit with bench mode on gets both on.
- **Power Strip:** the four buttons are SW1–SW4. The dashboard and `input.sw(n)`
  now show buttons 2–4 correctly (they read inverted). SW1 does the 30 s factory
  reset. The dashboard's meter readout no longer mixes values from two readings.
- **Power Strip EU: power endpoints.** The two ADE7953s are read every second
  and each outlet gets an Electrical Power Measurement endpoint (voltage,
  current, power, frequency; energy in RAM on the dashboard). The scaling is a
  fixed starting value for the model (26000 counts/V, 100000 counts/A, power
  derived from both) and not yet checked on hardware; outlet n is meter n/2,
  channel A or B. The US model (BL0973) still only logs raw registers.
- **Status LED:** an OTA started right after the first commissioning keeps its
  fast blink instead of switching to the heartbeat.
- **Settings and backups:** WiFi, hostname, SRP, WiFi mode and keepalive move
  from the NVS namespace `ota` to `settings` at the first boot. Backups are now
  version 5 and also hold the WiFi mode, keepalive, UART console and SW pull-up;
  version 4 backups still restore, with old slot types converted.
- **Code:** hardware profiles use relay and switch arrays, `ota.c` is split
  into `settings.c`, `wifi_coex.c` and `ota.c`, and the unused Kconfig pins are
  removed.

## 1.7.4 — 2026-12-15

- **Shelly Power Strip 4 Gen4 probe** (EU `S4PL-00416EU` and US
  `S4PL-00415US`, app code `PowerStrip`, zip `power-strip-gen4`). Untested on
  hardware. Four relays (new slot types 14 and 15 for relay 3 and 4), four
  local buttons (button 1 is the onboard button for 6x click and the 30 s
  reset), the 12-LED ring showing each outlet's relay on its own 3 LEDs, and the
  NTC on GPIO0 with overheat protection. The meters are only probed and logged:
  two ADE7953s on SPI on the EU model, two BL0973s on the US model. No power
  endpoints yet. Pins come from community hardware measurements; the NTC,
  GPIO19 (meter enable) and the meter types come from the PowerStrip 2.2.0 stock
  image. The factory model selects the profile automatically.
- **Generic Switch, rocker as push button** (slot type 13): a wall rocker
  reported as a momentary Generic Switch, one press per flip, so it works in
  Apple Home, which does not support the latching slot. See
  [SCRIPTS.md](SCRIPTS.md#rocker-switch-in-apple-home).

## 1.7.3 — 2026-12-06

- **Device type detected from the factory model.** When no device type is
  stored (after an install or a factory reset), the firmware reads the model ID
  from the factory `shelly` partition and selects the matching profile. Before,
  it always fell back to the Shelly 1 Gen4 profile. On a 1 Mini, 1PM Mini or EM
  Mini that profile reads the wrong pin as button, so the PCB button (6x click,
  30 s reset) stopped working after a factory reset. A type selected on the
  dashboard still takes precedence and is still wiped by a factory reset. If the
  model ID is missing or unknown, the Shelly 1 Gen4 profile is used as before.

## 1.7.2 — 2026-12-02

- **New device types: Shelly 1PM Mini Gen4, EM Mini Gen4 and Plug US Gen4**,
  with Web UI install zips for app codes Mini1PMG4, MiniEMG4 and PlugUSG4. Pins
  and BL0942 scaling are community hardware measurements, not traced from the
  stock images. Not yet tested with this firmware. The EM Mini zip uses that
  model's smaller fs slot. The Plug US LED ring shows the status LED.
- **BL0942 scaling per model.** The 1PM Gen4 now uses references measured on
  that board instead of the reference-design defaults (those read about 9 % low
  on voltage). Power and energy derive from the voltage and current references.
- **Pad hold released.** Relay and LED pins are released from the pad hold that
  stock firmware leaves on some models, so they respond after a Web UI install.

## 1.7.1 — 2026-12-01

- **1L Gen4: SW2 input enabled.** The 1L profile now reads SW2 (GPIO3) as
  `input.button_id()` 3, like on the 2L. Before, only SW1 was read.

- **Shelly 1L / 2L Gen4 relay control.** The "Shelly 1L Gen4" and "Shelly 2L
  Gen4" device types now switch their latching relays through the STM32. The
  firmware sends STES `0x50`/`0x51` after the handshake and confirms each switch
  through the state the STM reports. The state is re-read every 30 s. The UART
  and the protocol were confirmed with the 1.7.0 probe on a 1L. Switching works
  on a 1L. The 2L is not yet tested on hardware. See STES.md.

## 1.7.0 — 2026-11-05

- **Shelly 1L / 2L Gen4 probe profile.** New device types "Shelly 1L Gen4
  (probe)" and "Shelly 2L Gen4 (probe)", with Web UI install zips for app codes
  S1LG4 / S2LG4. The probe talks to the relay STM32 over UART1 (RX GPIO10,
  TX GPIO1, 115200) read-only: it sends the handshake and reads relays 0 and 1
  every 30 s, logging every byte. It never switches a relay and never drives the
  STM BOOT0 (GPIO5) or RESET (GPIO4) lines. See STES.md.

- **Built on ESP-IDF v6.0.2 and esp-matter `release/v1.6.1`** (was v5.5.5 /
  `release/v1.6`). cJSON now comes from the `espressif/cjson` managed
  component, since ESP-IDF 6 dropped its built-in `json` component.
- **i4 Gen4: Add-on enabled** for 1-Wire (DS18B20, GPIO16/GPIO9) and Analog IN
  (GPIO17). Digital IN stays off until its pin on the i4 is known.
- README: J6 pin 6 is labelled GPIO0 but is GPIO9 on the ESP32-C6.
- **Bound lamp behind another border router.** When resolving a bound peer
  times out, the module points its DNS client at the next unicast DNS/SRP
  server in the Thread Network Data and resolves once more. With several
  border routers (e.g. a Google Nest Hub next to an OpenThread BR) the server
  the SRP client picked may not answer for a lamp registered at another one.
  Commands that fail together switch the server only once, so they no longer
  ping-pong between two servers and land back on the one that just failed.
- **Presses no longer pile up while a bound lamp is unreachable.** A newer
  command for the same lamp and cluster replaces the one still waiting for a
  session, so a lamp that comes back gets one toggle instead of all of them.
- **6x PCB button no longer reboots the module** when the Add-on sensors run.
  Only the UART0 bus clock is switched off at boot; switching its source clock
  off too left the console without a clock after GPIO16/17 were handed back,
  so a log line filling the UART FIFO hung until the watchdog reset the chip.
- **Lua `color_temp_set` takes `{kelvin=K}`** and now also `{mireds=N}`.
  SCRIPTS.md documented `mireds`, but only `kelvin` was read, so a `mireds`
  call always sent the 2700 K (370 mireds) default. The docs now use `kelvin`.
- **SRP key check at boot.** Since ESP-IDF 6 OpenThread keeps the SRP
  client's signing key in PSA storage. If that key cannot sign, every SRP
  update fails (`SRP update error: invalid service structure detected`),
  Matter's DNS-SD never starts and bound lamps fail at once with
  `CASE failed ...: 3`. The module now logs `SRP key test:` lines and destroys
  an unusable key, so OpenThread generates a new one on its next SRP update.

## 1.6.9 — 2026-10-20

- **Shelly i4 Gen4** as a fifth device type: no relay, four switch inputs
  (SW1–SW4 = GPIO10/7/6/5, `input.button_id()` 0/3/4/5), onboard button GPIO4,
  status LED GPIO11. Pins from the stock `I4G4` image; the Add-on is not
  enabled on the i4 yet. Return-to-stock and the web-UI install zip know the
  `I4G4` app code.
- **Generic Switch slot types** (push button and latching): a Matter Switch
  server with the OnOff/Level/Color clients and Binding of the toggle slot.
  New Lua call `endpoint.event(evt [, count])` forwards `input.button_event()`
  names as InitialPress/ShortRelease/LongPress/LongRelease/MultiPressComplete
  or SwitchLatched events. `input.sw(n)` reads switch input 1–4.
- The occupancy sampling no longer busy-waits 100 ms out of every 300 ms at
  priority 5 (which froze the CHIP task for 100 ms at a time). The same 1000
  samples are now taken in 10 ms chunks with a tick of sleep in between, at
  priority 1.
- **WiFi next to Thread with more than one script slot.** Every slot had its
  own Lua state with the standard libraries, ~9 kB of heap each. With a second
  slot (e.g. the occupancy sensor next to a switch) a commissioned node had too
  little heap left for WiFi: the dashboard stopped loading over WiFi and Thread.
  All slots now share one Lua state, each script in its own `_ENV` table so
  variables stay per slot; an extra slot costs ~1–3 kB.
- A missing DS18B20 is logged once instead of every 60 s.
- SCRIPTS.md: the occupancy example only writes and logs on a state change.

## 1.6.8 — 2026-10-13

- **WiFi next to Thread: the dashboard loads and Thread stays reachable.** With
  a browser on the SoftAP (or STA) of a commissioned module the free heap ran
  down to ~1 kB, after which the page stopped loading over WiFi and Thread,
  Matter logged `PacketBuffer: pool EMPTY` and the web server `error in send :
  11`. A per-task heap trace showed no leak but too little headroom: the
  dashboard's parallel requests and TCP connections, incoming Thread packets
  and the WiFi driver together needed more than the ~17 kB that was left. Now:
  - the dashboard sends one request at a time and skips a poll while a request
    is pending or the tab is hidden;
  - the web server keeps at most 2 connections with a 1 kB request-header
    buffer, and each TCP socket queues at most 2 segments (2880 bytes);
  - OpenThread uses 64 message buffers instead of 128 (~8 kB more heap);
  - the WiFi window uses 4 + 4 dynamic WiFi RX/TX buffers.

  A commissioned module now has ~27 kB free with WiFi on and stays above
  ~7 kB with the dashboard open. Opening the dashboard over Thread and WiFi at
  the same time can still stall one of them.
- The WiFi window log line (`wifi_coex: …`) now shows the number of SoftAP
  clients, the lowest free heap since boot and the open TCP connections, and is
  logged once a minute, in *Always on* mode as well.
- **Board temperature (NTC) and overheat protection.** The 1 Mini, 1PM and 2PM
  Gen4 read their onboard NTC (GPIO4, GPIO3 and GPIO4; the 1 Gen4 has none)
  every 10 s. The value is shown on the Hardware tab as *Board temperature
  (NTC)* and available in Lua as `input.board_temperature()`. Above 95 °C on two
  consecutive readings while a relay is on, every relay is switched off and
  Matter reports the new state; the Hardware tab shows `OVERHEAT` until the
  board has cooled below 85 °C.

## 1.6.7 — 2026-09-08

- **Web-UI install package per model.** `tools/make-webui-ota-zip.py` now
  writes one zip per model (`1-gen4`, `1-mini-gen4`, `1pm-gen4`, `2pm-gen4`)
  with that model's Shelly app code (`S1G4`, `Mini1G4`, `S1PMG4`, `S2PMG4`) as
  manifest name. The single package always said `S1G4`, which the stock
  updater on the other models rejected with `Signature verification of
  manifest for S1G4 failed`
  ([#257](https://github.com/hencou/shelly_gen4_matter_module/issues/257)).
- **6× on the PCB button** also restores the UART0 serial console on GPIO16/17
  immediately, without a reboot and without bench mode, so the WiFi window can
  be debugged over J6 when the dashboard is unreachable. The Add-on sensor tasks
  pause until the next reboot; SW polarity is untouched. The wall-switch and
  Add-on inputs keep their old 6× behavior (WiFi window only).
- The WiFi window before commissioning keeps the reduced WiFi buffer set. With
  the driver's default buffers the heap ran down to a few hundred bytes under
  traffic: the station had an IP address but answered no ping, lost the AP
  and could not re-authenticate. While the window is open the log now reports
  link state, RSSI, channel and free heap every 10 s.
- Even with the reduced buffers only ~3 kB of heap was left before
  commissioning, so the dashboard failed with `httpd_sock_err: error in send :
  11`. The window before commissioning now shuts BLE down and releases its
  memory, and reboots when it closes so the module advertises for
  commissioning again.
- WiFi on a module that is **not commissioned yet** (fresh install, factory
  reset, Commission Mode) is usable again. Such a module advertises
  continuously over BLE for pairing, and BLE outranks WiFi in the radio
  arbiter: the station got an IP address but no ping or dashboard came
  through, and a laptop on the SoftAP never got a DHCP lease. The 10-minute
  window now pauses BLE pairing advertising while it is open and resumes it
  when it closes, and no longer registers the (idle) 802.15.4 stack with the
  arbiter in that state.
- **Always on** WiFi is only accepted once the device is commissioned; before
  that the dashboard reports why and offers the 10-minute window. A stored
  "Always on" on an uncommissioned module opens a 10-minute window at boot
  instead, and takes effect again after commissioning. Documented in the README.
- The 10-minute WiFi window on a module that is **not commissioned yet** is
  reachable from the browser again. With no Thread traffic to share the radio
  with, the station now stays awake (no modem sleep, which made the AP buffer
  every frame for the dashboard), and a Thread interface that is still up without a
  fabric is taken down for the window and brought back when it closes.
- Restoring a backup that includes the NVS image no longer crashes the module.
  The decoded image is staged in the unused `fs_0` partition while it uploads
  and, after a length/CRC check, copied over the `nvs` partition at the next
  boot before Matter/OpenThread start — the same deferred path the factory
  reset uses. Previously the live `nvs` partition was erased and rewritten
  underneath the running Matter, OpenThread and Lua stacks. An incomplete or
  corrupt upload is discarded and the current settings are kept. The Backup
  tab now shows progress while the file uploads.

## 1.6.6 — 2026-09-07

- Factory reset by holding the **onboard PCB button for 30 seconds**. Only the
  PCB button triggers it; the wall-switch (SW/SW2) and Add-on inputs never do.
  Uses the same safe path as the dashboard button: flag, reboot, wipe NVS
  before Matter/OpenThread start. The status LED blinks fast once accepted.
- Thread first after a reboot: with WiFi **Always on**, WiFi is started only
  once the node is attached to its Thread network (checked every 5 s, never
  before 15 s, at most 3 minutes), so the attach is not disturbed by WiFi
  traffic on the shared radio. The Thread watchdog keeps waiting while WiFi is
  on and never toggles the Thread interface underneath an active WiFi link.
- Thread traffic stays on the Thread interface while WiFi is connected. When
  the WiFi STA got an IP it became the default IPv6 route, so Matter group
  multicasts (`ff35::…`) and replies to peers behind a border router (ULA OMR
  addresses) were routed to WiFi and failed with `ERR_RTE` (CHIP `3000004`),
  leaving group bindings and CASE sessions dead as long as WiFi was on. An lwIP
  IPv6 route hook now steers multicast and `fc00::/7` destinations to Thread.
- Lua scripts may be up to 3999 bytes (was 2047); the management HTTP server
  stack grew accordingly.

## 1.6.5 — 2026-09-06

- WiFi has three modes on the dashboard: **Off**, **10 minutes** or **Always on**,
  next to Thread, switched at runtime without a reboot.
- Removing the module from a Matter controller re-opens the commissioning
  window (other fabrics stay); removing the last controller reboots into BLE
  commissioning. The module can always be brought back online without physical
  access.
- Group KeySet, group and binding limits raised so every endpoint can hold at
  least 4 group bindings (12 per module).
- Web factory reset wipes NVS on the next boot, before Matter/OpenThread start,
  instead of underneath them (fixes an OpenThread assert during reset).
- `/api/diag` lists the commissioned fabrics (index, compressed fabric ID, node,
  vendor, label).

## 1.6.4 — 2026-08-31

- **Thread-first boot**: an uncommissioned module starts straight in BLE
  commissioning, a commissioned one straight in Thread. The WiFi setup mode and
  the reboot-based WiFi/Thread mode switches are gone.
- **Temporary WiFi next to Thread**: 6× button press or the dashboard opens a
  10-minute WiFi window (STA with stored credentials, SoftAP `192.168.4.1`
  fallback) while Thread and Matter stay reachable; WiFi is torn down again
  without a reboot.
- SRP fallback server: when no Thread border router advertises a service
  registry, one module elects itself so Matter service discovery keeps working.
- Thread watchdog recovers a node that boots detached or as an MTD.
- Many stability fixes for radio sharing, heap sizing, HTTP socket handling and
  larger Lua script uploads.
- Documented the active-low/high polarity of every GPIO.

## 1.6.3 — 2026-08-23

- Unicast binding: a stale peer address no longer delays the first button press
  by 5 s, and a retried command is never delivered twice.

## 1.6.2 — 2026-08-22

- Built against **esp-matter release/v1.6 (Matter 1.6.0)** and ESP-IDF v5.5.5.
- Unicast bindings recover from a dead CASE session instead of dropping the
  command.
- Software version reported correctly so controllers stop offering an update for
  the running firmware.

## 1.6.1 — 2026-08-17

- Per-model GPIO map verified against the official Shelly stock firmware images
  (see `STOCK_GPIO.md`).
- Device log viewable in the dashboard (Log tab); DS18B20 1-Wire timing fixes.
- Management HTTP server starts on commissioning-complete instead of the next
  boot.

## 1.6.0 — 2026-08-10

- **Install from the stock Shelly web UI**: upload the `-ota.zip` package, no
  UART and no opening the device.
- **Return to stock** from the management page: fetches the official firmware
  for the module's model and restores the stock loader, partition table and
  boot state (hardware-verified).
- Own ESP-IDF bootloader with A/B OTA and rollback, migrated automatically on
  first boot.
- Illuminance Sensor endpoint (lux from Lua).

## 1.5.9 — 2026-08-05

- Temperature Sensor endpoint fix (MeasuredValue stayed null).
- Remote WiFi/Thread mode switch buttons; `tools/shelly-overview.sh` lists all
  modules found via mDNS/SRP.

## 1.5.4 — 2026-07-20 (through 1.5.8)

- **Shelly 2PM Gen4** support (dual relay, ADE7953 two-channel metering).
- Contact Sensor (BooleanState) endpoint settable from Lua.
- Management dashboard served over Thread (IPv6) as well as WiFi.
- Internal chip temperature available in Lua.
- Project renamed to `shelly_gen4_matter_module`.

## 1.5.3 — 2026-07-06

- **Multi-model firmware**: one image for Shelly 1 Gen4, 1 Mini Gen4 and 1PM
  Gen4, selected on the dashboard; BL0942 power metering on the 1PM.
- SRP server only as fallback, yielding to any Thread border router.
- Thread connectivity watchdog.
- Documented all OTA methods and installation from stock firmware.

## 1.5.1 — 2026-06-24

- Stock-compatible partition layout (partition table at 0x10000) so the Shelly
  web UI OTA path works.
- Matter data stored in the NVS partition; optional NVS dump in backups.
- Commission Mode button, chip_kvs backup/restore, `/api/diag` endpoint.

## 1.5 — 2026-06-16

- Matter OTA `.ota` build script and Shelly web UI `.zip` package.
- WiFi 10-minute auto-off.

## 1.4 — 2026-06-15

- Thread SRP server mode: Matter DNS-SD without an external border router.
- Group multicast bindings from firmware (KeySet, GroupKeyMap, ACL) so lamps
  accept multicast commands.

## 1.3 — 2026-06-09

- **Lua 5.4 scripting platform**: configurable Matter endpoints per script slot,
  edited from the web interface; dynamic endpoints based on slot configuration.
- Management dashboard with WiFi, Hardware, Scripts and Backup tabs.
- Smart boot: WiFi setup mode vs BLE commissioning mode.

## 1.2 — 2026-06-06

- Group setup script supports multiple switches; AddGroup/GroupKeyMap ordering
  fixes.

## 1.0 — 2026-06-05

- First release: Shelly 1 Gen4 as Matter-over-Thread light switch with
  dimming and colour-temperature gestures, relay endpoint, Shelly Plus Add-on
  inputs (DS18B20, digital, analog), Matter OTA requestor.

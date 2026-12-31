# GPIO mapping

The per-model pin table in `main/hw_config.c` used to come from published Gen4
pinout pages. This document records where each pin actually comes from: the
official Shelly stock firmware images.

## Method

Stock images are fetched per model from the official lookup endpoint that this
firmware already uses for return-to-stock:

```
https://updates.shelly.cloud/update/<app code>
```

| Model | App code | Version analysed |
|---|---|---|
| Shelly 1 Gen4 | `S1G4` | 2.0.0 |
| Shelly Mini 1 Gen4 | `Mini1G4` | 2.0.0 |
| Shelly 1PM Gen4 | `S1PMG4` | 2.0.0 |
| Shelly Mini 1PM Gen4 | `Mini1PMG4` | 2.0.0 |
| Shelly 2PM Gen4 | `S2PMG4` | 2.0.0 |
| Shelly i4 Gen4 | `I4G4` | 2.2.0-beta1 |


## Result

| Function | 1 Gen4 | Mini 1 Gen4 | 1PM Gen4 | 2PM Gen4 |
|---|---|---|---|---|
| Relay | 5 | 10 | 4 | 5 + 3 |
| Wall switch | 10 | 12 | 10 | 11 + 10 |
| Onboard button | 4 | 22 | 1 | 12 |
| Status LED | 15 | 5 | 11 | 18 |
| Add-on Analog IN | 17 | — | 17 | 17 |
| Add-on Digital IN | 18 | — | 12 | 1 |
| Add-on 1-Wire in/out | 16 / 9 | — | 16 / 9 | 16 / 9 |
| Power meter | — | — | BL0942, 7 + 6 (stock: UART0, this firmware: UART1) | ADE7953, IRQ 19 |
| Board NTC | — | 4 | 3 | 4 |


### Shelly i4 Gen4

The i4 image builds its inputs in one constructor that registers `input:0..3`
with GPIO10, GPIO7, GPIO6 and GPIO5 (same flags as the wall-switch input of the
1 Gen4), the onboard button as input 999 on GPIO4 (pull-up, active-low) and the
`sys_led` on GPIO11. There is no relay output.

| Function | i4 Gen4 |
|---|---|
| Relay | — |
| SW1 / SW2 / SW3 / SW4 | 10 / 7 / 6 / 5 |
| Onboard button | 4 |
| Status LED | 11 |
| Add-on 1-Wire in/out, Analog IN | 16 / 9, 17 (fixed UART0 / boot-strap pins on the J6 header, same layout as the other models) |
| Add-on Digital IN | not established (J6 pin 1, differs per model) |

The same image serves the i4 (`S4SN-0A24X`), i4 DC (`S4SN-0D24X`) and i4 Mini
(`S4SN-2A24X`). No per-model branch was found around the input constructor, so
the table is expected to hold for all three, but only the i4 values have been
looked at in detail.

### Shelly 1PM Mini Gen4 / EM Mini Gen4 / Plug US Gen4

These three maps are not traced from the stock images. They come from
community measurements on real hardware, including BL0942 references measured
per board.

| Function | 1PM Mini Gen4 | EM Mini Gen4 | Plug US Gen4 |
|---|---|---|---|
| Relay | 10 | — | 4 |
| Wall switch | 12 | — | — |
| Onboard button | 22 | 22 | 7 |
| Status LED | 5 (active-low) | 5 (active-low) | 6, 12 × WS2812 (GRB) |
| BL0942 TX / RX (UART1, 9600) | 20 / 19 | 20 / 19 | 18 / 19 (RX pull-up needed) |
| NTC | 4 | 4 | — |
| Other | — | PCF8563 RTC on I2C SDA 10 / SCL 11 (not used) | LTR-329 light sensor (not used) |

Stock firmware leaves pad hold on the relay and LED pins of the Minis and the
relay of the Plug US. The firmware now releases the hold on every relay and LED
pin at boot.

The EM Mini stock table (app code `MiniEMG4`, 2.2.0) differs from the rest of
the line: `app_0` 0x2F0000 at 0x20000, `fs_0` 0xC0000 at 0x310000, `app_1` at
0x3D0000, then `fs_1`, `emdata`, `zb_storage` and `shelly`. The firmware only
looks partitions up by name, so it runs on that table as is.

### Shelly Power Strip 4 Gen4

App code `PowerStrip` (2.2.0) serves both `S4PL-00416EU` (EU) and
`S4PL-00415US` (US). The image has the standard Gen4 partition table. Relay,
button, LED and SPI pins are not constants in the image (stock reads them from
its device configuration), so they come from community hardware measurements:

| Function | GPIO |
|---|---|
| Relays 1–4 | 4 / 2 / 3 / 1 |
| Buttons 1–4 | 20 / 22 / 23 / 21 |
| LED ring | 18, 12 × WS2812 (GRB), outlet n = LEDs 3n … 3n+2 |
| Meter SPI | SCLK 13, MOSI 11, MISO 12, CS 15 (meter 0) / 10 (meter 1) |
| Meter IRQ | 6 / 7 (community) or 5 / 6 (stock image), not used |
| UART | TX 16 / RX 17 |

From the stock image:

- **NTC** on GPIO0 (ADC), 10 kΩ, B = 3950. Stock switches off at 105 °C and
  back on below 95 °C; this firmware keeps its own 95 °C limit.
- **GPIO19** is driven high before the meters start (likely meter enable or
  reset).
- **Meter detection:** stock first reads the ADE7953 `VERSION` register (0x702)
  in SPI mode 3 at 1 MHz. Without an answer it reads BL0973 register 0x09 in SPI
  mode 1 at 700 kHz. BL0973 frames: read = `0x82, reg` then 3 data bytes and a
  checksum, write = `0x81, reg, 3 data bytes, checksum`, checksum =
  `~(cmd + reg + data)`.
- **Calibration is per device, not in the image.** Stock has gains per meter
  and channel (`calib.gains0/1`: `avgain`, `aigain`, `awgain`, `bvgain`,
  `bigain`, `bwgain`, `phcala`, `phcalb`) with the factory data and writes them
  into the ADE7953 gain registers, plus scale and offset settings per meter
  (`ade7953_0/1`: `voltage_scale`, `current_scale_0/1`, `apower_scale_0/1`, ...;
  `bl0973_0/1`: `voltage_scale`, `current_scale`, `power_scale_a/b`, ...). The
  image holds no default values for them, so this firmware uses a fixed
  starting value per model until a strip backup or a known-load measurement is
  available.

### Shelly 1L Gen4 / 2L Gen4

The relays sit behind an STM32 driven over UART. See [STES.md](STES.md) for
the pins (SW1 6, SW2 3, button 7, LED 9, STM UART1 RX 10 / TX 1, BOOT0 5,
RESET 4) and the protocol. Supported since 1.7.1: the 1L is tested on hardware,
the 2L is not yet.

### Notes on individual findings:

- **Add-on Digital IN is not the same pin on every model.** This firmware drove
  GPIO18 on all of them, which on a 2PM is the status LED. Digital IN is now a
  profile field (`addon_digital_gpio`) instead of a Kconfig constant.
- **Mini has no Add-on.** Both Mini images contain no OneWire/DHT code at all
  (no `shelly_dht22.cpp`, no add-on pin struct), which confirms `has_addon =
  false` for that profile.
- **2PM per-model pin table.** Stock keys a pin table on the model string; for
  `S4SW-002P16EU` it holds `11, 10, 5, 3, 12, 18, 4, 19` — switch 1/2, relay
  1/2, button, LED, the NTC temperature-sensor ADC pin
  (`shelly_temp_sensor_ntc.cpp`, GPIO4) and the ADE7953 IRQ.
- **ADE7953 I2C SDA/SCL could not be recovered.** Stock takes them from the
  device configuration stored in NVS rather than from a compile-time constant,
  so the image does not contain them. The values in `hw_config.c` (SDA 6, SCL 7)
  remain unverified; the IRQ (19) is confirmed.
- **BL0942 UART.** The 1PM sets up UART0 with GPIO7 and GPIO6, matching the pair
  this firmware uses. Which of the two is TX and which is RX is not established
  by the call site, so that assignment is still unverified.

## Add-on signal details

Shelly Plus Add-on via the J6 connector. The GPIO numbers below are those of the
Shelly 1 Gen4; Digital IN differs per model (see the tables above).

| GPIO | Function |
|---|---|
| **GPIO9** | 1-Wire TX — DS18B20 commands via ISO7221A isolator. **Active-low** open-drain signalling (idle high); the isolator does not invert, so driving GPIO9 low pulls the bus low |
| **GPIO16** | 1-Wire RX — DS18B20 responses via isolator. **Active-low**, idle high; a presence pulse reads as low |
| **GPIO17** | Analog IN — occupancy sensor (e.g. HLK-LD2410S). **Active-high** PWM duty cycle with internal pull-down; ≥25 % duty (≈2.5 V on the 0–10 V scale) counts as occupied |
| **GPIO18** | Digital IN — TTP223 capacitive touch / add-on switch. **Active-low**, internal pull-up (touch/contact active pulls the pin low). The Add-on terminal itself is active-low too (Shelly specifies −15 V…0.5 V = true, 2.5 V…15 V = false), so the isolator passes the level through uninverted. The stock firmware's "invert digital input" setting does not exist here — invert it in your Lua script if you need the opposite sense |

## Model string → app code

The factory model ID in the `shelly` partition maps to an app code and a
hardware profile in `main/stock_fw.c`. The standard-size strings come from the
stock images themselves; the Mini images carry no model string, so the Mini,
Plug, 1L and 2L IDs are the model IDs these devices report in
`Shelly.GetDeviceInfo`:

| Model string | App code | Device type |
|---|---|---|
| `S4SW-001X16EU` | `S1G4` | Shelly 1 Gen4 |
| `S4SW-001X15UL` | `S1G4` | Shelly 1 Gen4 UL (model ID from the device label, confirmed working by a community user) |
| `S4SW-001X8EU` | `Mini1G4` | Shelly 1 Mini Gen4 |
| `S4SW-001P16EU` | `S1PMG4` | Shelly 1PM Gen4 |
| `S4SW-001P8EU` | `Mini1PMG4` | Shelly 1PM Mini Gen4 |
| `S4SW-002P16EU` | `S2PMG4` | Shelly 2PM Gen4 (confirmed working by a community user) |
| `S4SN-0A24X` / `S4SN-0D24X` / `S4SN-2A24X` | `I4G4` | Shelly i4 Gen4 |
| `S4SW-0A1X1EUL` | `S1LG4` | Shelly 1L Gen4 |
| `S4SW-0A2X4EUL` | `S2LG4` | Shelly 2L Gen4 |
| `S4EM-001PXCEU16` | `MiniEMG4` | Shelly EM Mini Gen4 |
| `S4PL-00116US` | `PlugUSG4` | Shelly Plug US Gen4 |
| `S4PL-00416EU` / `S4PL-00415US` | `PowerStrip` | Shelly Power Strip 4 Gen4 |

Without a stored device type the firmware selects the profile from this table;
an unknown model falls back to Shelly 1 Gen4.

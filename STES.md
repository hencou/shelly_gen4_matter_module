# Shelly 1L Gen4 / 2L Gen4: stock analysis (STES protocol)

Status: **analysis only, nothing implemented.** Everything below comes from
static disassembly of the stock images `S1LG4` 2.0.1 and `S2LG4` 2.0.1. None of
it has been checked on a device. Items marked *open* are not established yet.

## Architecture

The ESP32-C6 does not drive the relays. A separate STM32 microcontroller
switches bistable (latching) relays and is controlled over a UART with a small
framed protocol that stock calls **STES** (`shelly_stes.cpp`,
`shelly_stes_latch_relay.cpp`). The ESP can also flash the STM through the
STM32 ROM bootloader (`shelly_stm32bl*.cpp`, BOOT and RESET lines driven by the
ESP). Stock does that at boot from `lpsu.bin` when the STES version does not
match ("STES protocol version different!").

## Pins (identical on 1L and 2L)

| Function | GPIO | Evidence |
|---|---|---|
| SW1 | 6 | `InputPeripheral(id 0, gpio 6, 1, 2)` |
| SW2 | 3 | `InputPeripheral(id 1, gpio 3, 1, 2)` |
| Onboard button | 7 | `InputPeripheral(id 999, gpio 7, 0, 1)`, as on the other models |
| Status LED | 9 | output `999, gpio 9` passed to the `sys_led` constructor |
| Relay(s) | — | via the STM, not a GPIO |
| NTC | *open* | `shelly_temp_sensor_ntc.cpp` is present; pin not established |
| STM UART | UART1, RX GPIO10, TX GPIO1, 115200 8N1 | board init constructs the STES UART transport as `(uart 1, rx 10, tx 1, baud 0x1C200)` (S1LG4 `0x4200a046`, S2LG4 `0x4200a216`) |
| STM BOOT0 / RESET | GPIO5 / GPIO4 | STM32 bootloader connection constructed with packed bytes `04 05 01 0A 01` = reset 4, boot 5, uart 1, rx 10, tx 1 (logged as `STM pin configuration: …`) |

The switch inputs use flag value `2` where the 1 Gen4 wall switch uses `0`;
what that flag selects is *open*.

## Frame format

Both directions:

```
AA 55 | LEN | CMD | PAYLOAD (LEN-1 bytes) | CHK
CHK = ~((LEN - 1) + CMD + sum(PAYLOAD)) & 0xFF
```

- The `AA 55` preamble is a 2-byte constant in `.data`. The receiver syncs on
  `AA`, `55`, then reads `LEN`.
- The receiver collects `LEN` bytes (CMD + payload) and compares the trailing
  `CHK` with the same formula ("STES protocol checksum error!").
- The sender limits the payload to 8 bytes.
- Replies from the STM carry `CMD | 0x80`.

## Commands (ESP → STM)

| CMD | Payload | Meaning |
|---|---|---|
| `0x30` | `[0x00]` | Handshake / version. Until it is answered, every other reply is rejected ("STES not established …"). |
| `0x50` | `[relay]` | Relay ON (`relay` = 0 or 1, `0x51 - on`) |
| `0x51` | `[relay]` | Relay OFF |
| `0x52` | `[relay]` | Read relay state; sent after the handshake once per relay, 0 then 1 ("Just read Relay %d") |
| `0x63` / `0x64` | `0x64`: 16-bit big-endian value | Config get/set ("ParseConfig …") |

## Replies (STM → ESP)

- `0xB0` (handshake): `payload[0] = 0` (status), `payload[1] = 0`,
  `payload[2] = 1` → established ("STES protocol version equal [%d,%d]").
  Bytes 5–12, when present, are stored as version/config info.
- `0xE3` / `0xE4`: config replies.
- Any other reply: `payload[3..4]` is a 16-bit value. The frame is then handed
  to the registered handlers; the latch-relay handler (`ParseLRelay`) checks
  the relay count (`STES_NUM_LRELAYS`) and a per-relay state.
- Replies to `0x50`/`0x51`/`0x52` (`ParseLRelay`, S1LG4 `0x421804d0`): the
  payload must be exactly 3 bytes `[status, relay, state]`. `status` 0 = OK;
  `0x12` is a second accepted status (meaning *open*); anything else is
  "CMD status error". `relay` must be 0 or 1. `state` is stored per relay;
  value `2` takes a separate path (meaning *open*, possibly "unknown").

## Timing

- 1000 ms timer at init.
- 400 ms reply timeout after each send ("STES protocol no STM reply!").
- 50 ms between handling a reply and the next send.
- Whether the STM expects a periodic keepalive is *open*.

## Read-only probe

Device types *Shelly 1L Gen4 (probe)* and *Shelly 2L Gen4 (probe)* run
`main/stes_probe.c`. Every 30 s the probe sends the handshake `0x30 [00]` and then
`0x52 [relay]` for relays 0 and 1. It logs each frame as `stes: TX …` /
`stes: RX …`, plus a decoded `relay N: status … state …` line. It never sends
`0x50`/`0x51`/`0x63`/`0x64` and leaves GPIO4/GPIO5 alone. Install it with the
`1l-gen4` / `2l-gen4` Web UI zip, then select the matching device type on the
management page and reboot. The default 1 Gen4 profile keeps GPIO5 (STM BOOT0)
low and only reads GPIO4/GPIO10, so the STM boots normally in the meantime.

## What is needed before implementing

1. ~~UART number, pins and baud~~: established above (UART1, GPIO10/GPIO1, 115200).
2. The relay-status reply layout, and the 2L relay index mapping.
3. A unit to test on, powered from an isolated supply. Without a neutral the
   PCB sits at mains potential.
4. A safe fallback: never send the STM bootloader sequence, and do not switch
   when the handshake fails.

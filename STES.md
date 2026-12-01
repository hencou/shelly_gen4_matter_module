# Shelly 1L Gen4 / 2L Gen4: stock analysis (STES protocol)

Status: **implemented in `main/stes.c` (1.7.1).** The protocol below comes from
static disassembly of the stock images `S1LG4` 2.0.1 and `S2LG4` 2.0.1. The
UART, the frame format, the handshake, the `0x52` reply and relay switching
(`0x50`/`0x51`, from a Lua script on SW1) are confirmed on a 1L (see
*On-device capture*). **The 1L works.** The 2L is not yet confirmed on hardware.
Items marked *open* are not established yet.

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

## On-device capture (1L, relay off)

Captured with the 1.7.0 read-only probe:

```text
TX AA 55 02 30 00 CE    handshake
RX AA 55 04 B0 00 00 01 4B    status 0, established (no version bytes)
TX AA 55 02 52 00 AC    read relay 0
RX AA 55 04 D2 00 00 00 2A    status 0, relay 0, state 0 (off)
TX AA 55 02 52 01 AB    read relay 1
RX AA 55 04 D2 00 01 FF 2A    status 0, relay 1, state 0xFF (no relay 1 on the 1L)
```

With the 1.7.1 driver, `output.relay_toggle()` from a script on SW1 switches the
1L relay on and off.

## Firmware driver

Device types *Shelly 1L Gen4* / *Shelly 2L Gen4* (`stes_relays` = 1 / 2) route
`relay_set_ch()` to `stes.c`. One task owns UART1. It handshakes every 1 s until
the STM answers, then reads each relay with `0x52`. When a requested state differs
from the state the STM reported, it sends `0x50 [ch]` (ON) or `0x51 [ch]` (OFF),
the same mapping as stock (`cmd = 0x51 - on`). It gives up after 3 attempts until
the next request, and re-reads the states every 30 s. Three failed exchanges in a
row trigger a new handshake. GPIO4 (RESET) and GPIO5 (BOOT0) are never touched,
and nothing is sent to the STM before the handshake succeeds. Raw frames are
logged at debug level, except for ON/OFF commands, which are logged at info level.

## Open

1. The 2L relay index mapping, and what `0xFF` means on a 2L.
2. The meaning of status `0x12` and state `2`.

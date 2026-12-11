# Hardware

## Parts

| Part | Notes | Approx. price |
|---|---|---|
| ESP32 DevKit, 30-pin (ESP32-D0WD, 4 MB flash) | any ESP32 board with 4 MB flash works; pin labels below are for the 30-pin DevKit V1 | $4–8 |
| DHT11 module | `VCC`, `GND`, `DAT`; reports tenths of a degree, accuracy ±2 °C | $1–2 |
| IR LED module (KY-005) | `S`, middle pin (unused), `−` | $1 |
| IR receiver module (KY-022 / VS1838B) | `+`, `−`, `S`; only needed while learning a remote | $1 |
| Breadboard and jumper wires | male–female wires for the modules, two male–male for the power rails | $3 |
| USB power supply (5 V, 1 A) and cable | | |

Optional, for more IR range: an NPN transistor (2N2222, S8050, BC547), a 1 kΩ and a
22–47 Ω resistor. Optional alternative transmitter: a Flipper Zero on Unleashed
firmware (see below).

## Wiring

![Wiring diagram](wiring.svg)

| Module pin | ESP32 pin |
|---|---|
| DHT11 `VCC` | `3V3` |
| DHT11 `GND` | `GND` |
| DHT11 `DAT` | `D4` (GPIO4) |
| IR LED `S` | `D18` (GPIO18) |
| IR LED `−` | `GND` |
| IR receiver `+` | `3V3` |
| IR receiver `−` | `GND` |
| IR receiver `S` | `D19` (GPIO19) |

All five ESP32 pins are on the same side of the 30-pin DevKit. Power the modules from
`3V3`, never from `VIN`/`5V`: the DHT11 and the receiver pull their data lines up to
their supply, and the ESP32's inputs are not 5 V tolerant.

### On a breadboard

The DevKit is wide: inserted across the centre gap it covers every free hole next to
one of its rows. Put the `3V3` side in row **b** and the other side in row **j**. Row
**a** then stays free next to every pin on the `3V3` side, and the power rails along
that edge are right there:

1. Jumper `3V3` (row a, its column) to the red `+` rail, and `GND` to the blue `−` rail.
2. Module power and ground go to the rails; the three signal wires go into row **a** in
   the columns of `D4`, `D18` and `D19`.

### IR range

The KY-005 module has no transistor, so the GPIO powers the LED directly. The firmware
sets that pin to its strongest drive (about 40 mA peak); in practice this reaches
roughly a metre and works best aimed straight at the AC's receiver window. Place the
board accordingly, and extend the DHT11 wires if the sensor should sit elsewhere in the
room (away from the AC's cold air stream).

For several metres, drive the LED through a transistor:

```
GPIO18 ──[1 kΩ]── B    NPN (2N2222 / S8050 / BC547)
                  E ── GND
3V3 ──[22–47 Ω]── LED anode (KY-005 S)
                  LED cathode (KY-005 −) ── C
```

The resistor sets the LED current (about 40–80 mA pulses at the carrier's 50 % duty), and the ESP32
pin only supplies the few milliamps the transistor's base needs.

## Flipper Zero as the transmitter

A Flipper Zero on [Unleashed](https://github.com/DarkFlippers/unleashed-firmware)
firmware can replay the learned signals instead of the IR LED, with a much stronger
emitter. It runs `flipper/ac_relay.js` and talks to the ESP32 over UART:

| Flipper pin | ESP32 pin |
|---|---|
| 13 (TX) | `RX2` (GPIO16) |
| 14 (RX) | `TX2` (GPIO17) |
| 18 (GND) | `GND` |

`flipper.py` installs the script and the signals learned on the Flipper (see its
`--help`). Switch transmitters with **Use Flipper / Use IR LED** on the web page.

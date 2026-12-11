# cooler

[![Release](https://img.shields.io/github/v/release/sm-th/cooler)](https://github.com/sm-th/cooler/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![PlatformIO](https://img.shields.io/badge/PlatformIO-ESP32-orange)](https://platformio.org/)

**An open hardware thermostat, about $15 in parts, for air conditioners that only have an IR remote.**

An ESP32 reads the room temperature, learns the ON and OFF buttons of your AC's
remote, and switches the AC itself: on when the room gets warm, off when it's cool. You
watch and control it from a web page on your network and from a Telegram bot from
anywhere. New firmware is announced in Telegram and installed with one tap, signed and
with automatic rollback, so a device in another country never needs a cable.

![Wiring: ESP32, DHT11, IR LED and IR receiver](docs/wiring.svg)

## Features

- **Thermostat that stays a thermostat.** It runs alone on its own core; Wi-Fi,
  Telegram and updates run in a separate task and can't hold it up.
- **Works with any IR remote.** Learns the raw ON and OFF signals; no protocol
  database, no brand list.
- **Night schedule.** Automatic switch-on only during chosen hours; automatic
  switch-off around the clock, which also turns off an AC someone started by hand.
- **Compressor-friendly.** Median-filtered readings, hysteresis, and a rest period
  before switching on again.
- **Telegram bot.** A control panel with buttons, room and outdoor weather at a glance,
  every on/off reported with who or what did it, works through any NAT.
- **Web page.** Status, manual control, thresholds, schedule, IR learning and tests,
  device setup; optional password.
- **Moves house easily.** In a new place it opens a `cooler-setup` Wi-Fi network to
  pick the local network from a phone, then posts its new address to Telegram.
- **Safe remote updates.** Releases are built and signed in CI, announced in
  Telegram, and installed on request; a version that can't reach Wi-Fi, GitHub and
  Telegram within 3 minutes is rolled back by the bootloader.
- **No secrets in the firmware.** Tokens and passwords are entered on the device and
  stay in its flash.

## How it works

```mermaid
flowchart LR
  S[DHT11] --> E[ESP32]
  E -- IR --> AC[Air conditioner]
  R[Remote] -. learn once .-> E
  E <--> W[Web page<br/>local network]
  E <--> T[Telegram bot]
  G[GitHub Releases<br/>signed firmware] --> E
```

| Rule | |
|---|---|
| Room ≥ *turn on at* | AC on, if inside the schedule window (default 00:00–12:00) |
| Room ≤ *turn off at* | AC off, at any time |
| Manual on/off | overrides automation for 30 minutes |
| After switching off | 3 minutes compressor rest |

## Quick start

1. **Build it.** An ESP32 DevKit, a DHT11, a KY-005 IR LED and a KY-022 IR receiver on
   a breadboard: [hardware and wiring](docs/hardware.md).
2. **Flash it.** `pio run -e esp32dev -t upload` (or `nix develop` first for the
   toolchain).
3. **Connect it.** Join the `cooler-setup` Wi-Fi from a phone and pick your network.
4. **Set it up.** Open its web page, set passwords, time zone and the Telegram bot.
5. **Teach it.** Press **Learn**, then ON and OFF on the AC remote.

Step-by-step: [setup](docs/setup.md).

## Documentation

- [Hardware and wiring](docs/hardware.md): parts, wiring, breadboard layout, more IR
  range, Flipper Zero as the transmitter
- [Setup](docs/setup.md): flashing, Wi-Fi, web page, Telegram bot, learning the remote,
  how the thermostat decides
- [Updates and releases](docs/updates.md): release flow, signing, rollback, forks
- [Architecture](docs/architecture.md): tasks, shared state, storage, flash layout
- [Contributing](CONTRIBUTING.md)

## Status

Running daily on a split-system AC. Known limits: IR is one-way, so the device can't
confirm the AC reacted; the KY-005 module reaches about a metre without a transistor;
the DHT11 is accurate to ±2 °C.

## License

MIT, see [LICENSE](LICENSE).

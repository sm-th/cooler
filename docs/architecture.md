# Architecture

## One rule

The thermostat is the point of the device; everything else is a convenience. No
network problem, update or bug in an optional feature may stop it from switching the
AC.

## Tasks

```mermaid
flowchart LR
  subgraph core1["loop() — thermostat"]
    DHT[DHT11 reading<br/>median of 5] --> D{decide}
    D --> IR[IR LED / Flipper]
    RX[IR receiver<br/>learning] --> S
    D --> S[(shared state<br/>mutex)]
  end
  subgraph core0["networkTask()"]
    W[Wi-Fi + setup portal] --- WEB[web page / LAN upload]
    TG[Telegram bot] --- OTA[update checks]
  end
  WEB <--> S
  TG <--> S
  S -. outbox .-> TG
  OTA -- install --> DL[download task]
```

- **`loop()`** runs only the thermostat: read the sensor, decide, send IR, capture IR
  while learning. It never touches the network.
- **`networkTask()`** runs Wi-Fi and the setup portal, the web server, the Telegram
  bot, the queue of outgoing Telegram messages, and update checks. TLS handshakes and
  slow networks stall only this task.
- **The download task** exists while an update downloads, with its own stack.
- **Shared state** (thresholds, schedule, AC state, learned signals, settings) is
  guarded by one recursive mutex. The network task holds it only to read or change
  state, never across network I/O; messages the thermostat raises go into an outbox
  that the network task sends.

`/status` reports `thermostat_ms`, the time since `loop()` last completed a pass: it
should stay in single milliseconds.

## Files

| File | |
|---|---|
| `src/main.cpp` | thermostat, IR, web page, Telegram commands, Wi-Fi, setup |
| `src/telegram.cpp`, `src/telegram.h` | Bot API client: reads every reply to its end, any size |
| `src/weather.cpp`, `src/weather.h` | optional outdoor weather from Open-Meteo |
| `src/ota.cpp`, `src/ota.h` | update checks, signed downloads, self-test, rollback |
| `src/ota_key.h` | public half of the release signing key |
| `scripts/version.py` | bakes `git describe` into `FW_VERSION` |
| `scripts/sign-release.sh` | signs an image and writes `manifest.json` |
| `.github/workflows/release.yml` | release-please and the signed firmware build |
| `flipper/ac_relay.js`, `flipper.py` | optional Flipper Zero transmitter |

## Storage

Settings live in NVS (the ESP32's key-value flash), namespace `cooler`: thresholds,
schedule, automation switch, transmitter, learned IR signals, time zone, web and
setup-AP passwords, Telegram token and chat ids. Namespace `ota` remembers a version
being installed, the reason a version failed, and which version was rolled back.
Wi-Fi credentials are kept by the ESP32 Wi-Fi driver. None of this is in the firmware
image, so published releases carry no secrets.

## Flash layout

`min_spiffs.csv`: two 1.9 MB app slots (one runs, the other receives updates) and NVS.
The bootloader is built with rollback support: a new image boots *pending verify* and
must call `esp_ota_mark_app_valid_cancel_rollback()` (the update module does, after the
self-test), otherwise the next reset returns to the previous slot.

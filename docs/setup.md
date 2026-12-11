# Setup

## Build and flash

Everything builds with [PlatformIO](https://platformio.org/). The repository has a
Nix dev shell with PlatformIO, esptool and Python (`nix develop`, or `direnv allow`);
`pip install platformio` works just as well.

```sh
pio run -e esp32dev -t upload                        # first flash, over USB
pio device monitor                                   # serial log, 115200 baud
COOLER_HOST=192.168.1.50 pio run -e lan -t upload    # later, over the local network
```

The `lan` environment posts the firmware to the device's `/update` endpoint; add
`COOLER_WEB_PASS=...` once the web page has a password. Releases are installed over
the internet instead, see [updates.md](updates.md).

## First boot

1. **Wi-Fi.** With no known network in range the device opens the access point
   `cooler-setup`. Join it from a phone (the setup page opens by itself, otherwise go to
   `192.168.4.1`), choose **Configure WiFi**, pick a 2.4 GHz network and enter its
   password. The device remembers it; in a new place it opens `cooler-setup` again
   while still retrying the old network every minute.
2. **Web page.** Open the device's address (from the router, the serial log, or the
   Telegram message it posts on boot).
3. **Setup section.** Set a password for the page (user `admin`), a password for the
   `cooler-setup` network, and your time zone as a POSIX TZ string, e.g. `UTC0`,
   `CET-1CEST,M3.5.0,M10.5.0/3`, `EST5EDT,M3.2.0,M11.1.0`. Optionally add a location as
   `latitude,longitude` to show the outdoor weather from [Open-Meteo](https://open-meteo.com/)
   next to the room temperature. Leave a secret field blank to keep it and enter `-` to
   clear it.

## Telegram bot

1. Message [@BotFather](https://t.me/BotFather), send `/newbot` and copy the token.
2. Paste it into **Setup → Telegram bot token** and save.
3. Add the bot to a group (or message it directly) and send `/start`. The bot answers
   "This chat can't control the AC. Chat id: …".
4. Put that id into **Telegram chat ids** (comma-separated; group ids are negative).

From then on the bot posts the device's address after every boot, reports every time
the AC is switched and by whom, and announces new firmware with an **Install update**
button.

| Command | |
|---|---|
| `/status` | control panel: on/off/auto, thresholds ±0.5 °C, automation, schedule, learning, tests |
| `/on`, `/off`, `/auto` | switch now (held for 30 minutes), back to automation |
| `/set 27.5 26.3` | turn-on and turn-off temperatures |
| `/schedule 00:00 12:00`, `/schedule off` | hours when automatic switch-on is allowed |
| `/automation on`, `/automation off` | master switch |
| `/learn` | learn a remote: ON, then OFF |
| `/version` | firmware version and the last update check |
| `/update` | install the latest release |
| `/rollback` | return to the previous firmware |

## Learning the remote

Connect the IR receiver, press **Learn** (web page) or **Learn remote** (Telegram),
then press ON and, when asked, OFF on the AC's remote, a few centimetres from the
receiver. Each press has two minutes. The raw signals are stored on the device;
check them with **Test ON / Test OFF**, then the receiver can be unplugged.

## How the thermostat decides

- **On** when the room reaches *turn on at*, but only inside the schedule window
  (default 00:00–12:00) or at any time with the schedule off.
- **Off** when the room cools to *turn off at*, at any time of day. This also switches
  off an AC someone turned on with its own remote: the room cooling past the
  threshold is the signal.
- After switching off, the compressor rests 3 minutes before the next switch-on.
- **Turn on / Turn off** on the page or in Telegram override automation for 30
  minutes; a manual *on* ends as soon as the room is cool. **Auto** hands control
  back immediately.
- The temperature is the median of the last five readings, so one bad DHT11 reading
  doesn't switch anything.
- IR is one-way: the device can't see whether the AC actually reacted, and the
  page shows the last command sent.

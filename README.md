# cooler

An ESP32 thermostat for an air conditioner that only has an IR remote. It reads the
room temperature, learns the remote's ON and OFF signals, and switches the AC itself.
You control it from a web page on the local network and from a Telegram bot anywhere.
Firmware updates arrive over the internet as signed releases, with automatic
rollback, so a device in another country can be fixed without a cable.

## What it does

- **Thermostat.** Turns the AC on at one temperature and off at a lower one, with a
  median filter for sensor noise and a 3-minute compressor rest after switching off.
- **Night schedule.** Auto-on only during the chosen hours; auto-off works all day, so
  an AC switched on by hand turns itself off once the room is cool.
- **Learns any remote.** Press ON, then OFF on the remote in front of the IR receiver;
  the raw signals are stored on the device and replayed through an IR LED.
- **Web page.** Temperature, humidity, AC state, manual on/off/auto, thresholds,
  schedule, IR learning and tests, device setup.
- **Telegram bot.** A control panel with buttons, commands, and a message every time
  the AC is switched, saying who or what did it. Works through any NAT.
- **Wi-Fi setup portal.** In a new place the device opens the `cooler-setup` network;
  pick the local Wi-Fi from a phone. The saved network keeps being retried.
- **Remote updates.** Announces signed releases from GitHub and installs them on
  `/update`, without ever pausing the thermostat; a new version must pass a
  self-test or the device returns to the previous one.

## Hardware

| Part | Notes |
|---|---|
| ESP32 DevKit (30-pin, ESP32-D0WD) | any ESP32 with 4 MB flash |
| DHT11 temperature/humidity module | `VCC`, `GND`, `DAT` |
| IR LED module (KY-005) | `S`, `−`; better range with a transistor, see below |
| IR receiver module (KY-022 / VS1838B) | `S`, `+`, `−`; only needed to learn a remote |
| Breadboard, jumper wires, USB power supply | |

Wiring (pins are GPIO numbers, labelled `D4`, `D18`, `D19` on most boards):

| Module pin | ESP32 |
|---|---|
| DHT11 `VCC` / `GND` / `DAT` | `3V3` / `GND` / `D4` |
| IR LED `S` / `−` | `D18` / `GND` |
| IR receiver `+` / `−` / `S` | `3V3` / `GND` / `D19` |

On a breadboard, the 30-pin DevKit fits with its `3V3` row in row **b** and the other
row in **j**: row **a** stays free next to every pin on the `3V3` side, and the power
rails along that edge carry `3V3` and `GND` to the modules.

The KY-005 module drives its LED straight from the GPIO (the firmware raises the pin
to its maximum drive), which reaches about a metre and is picky about the angle. For
several metres, drive the LED through an NPN transistor (2N2222, S8050, BC547): base
to `D18` through 1 kΩ, emitter to `GND`, LED and a 22–47 Ω resistor from `3V3` to the
collector.

A Flipper Zero running Unleashed firmware can be the transmitter instead
(`flipper/ac_relay.js`, `flipper.py`); the IR LED is simpler.

## Build and flash

The dev shell has PlatformIO and esptool (`nix develop`, or `direnv allow`); plain
`pip install platformio` works too.

```sh
pio run -e esp32dev -t upload          # first flash, over USB
COOLER_HOST=192.168.1.50 pio run -e lan -t upload   # later, over the local network
```

## First setup

1. Power the board. It opens the Wi-Fi network `cooler-setup`; join it from a phone,
   choose your network and enter its password.
2. Find the device's address in your router (or the serial log) and open it.
3. In **Setup**, set a password for the page, a password for `cooler-setup`, and your
   time zone as a POSIX TZ string (`UTC0`, `CET-1CEST,M3.5.0,M10.5.0/3`).
4. Telegram: create a bot with @BotFather, paste its token in **Setup**, add the bot
   to a group and send `/start`. The bot replies with the chat id; add it to the
   allowed chats. From then on the bot also posts the device's address when it boots.
5. Connect the IR receiver and press **Learn**, then ON and OFF on the AC remote.
   Check them with **Test ON / Test OFF**.

## Telegram commands

| Command | |
|---|---|
| `/status` | control panel with buttons |
| `/on`, `/off`, `/auto` | switch now (held for 30 minutes), back to automation |
| `/set 27.5 26.3` | turn-on and turn-off temperatures |
| `/schedule 00:00 12:00`, `/schedule off` | hours when auto-on is allowed |
| `/automation on`, `/automation off` | master switch |
| `/learn` | learn a remote: ON, then OFF |
| `/version` | firmware version and last update check |
| `/update` | install the latest release now |
| `/rollback` | return to the previous firmware |

## Remote updates

Releases follow [Conventional Commits](https://www.conventionalcommits.org/):
`feat:` bumps the minor version, `fix:` the patch, `feat!:` or `BREAKING CHANGE:` the
major. On every push to `master`, release-please keeps a release PR with the next
version and changelog; merging it tags `vX.Y.Z`, and `.github/workflows/release.yml`
builds that tag, signs it with the release key and attaches `firmware.bin` and
`manifest.json` to the release. Devices check `releases/latest/download/manifest.json`
at boot and every 15 minutes and announce a newer version in Telegram; nothing is
installed until someone sends `/update`.

- The thermostat comes first: it runs on every pass of the main loop, before any
  networking, and the download runs in a separate task while it keeps working.
- The image is streamed into the idle app slot and only made bootable once its
  SHA-256 matches the manifest and the ECDSA P-256 signature verifies against the
  public key in `src/ota_key.h`.
- The new version boots on probation. Within 3 minutes it must connect to Wi-Fi,
  reach the update server and reach Telegram; otherwise, or if it crashes first, the
  bootloader returns to the previous version and the bot reports it.
- If the device crashes during a download, it reports that after the reboot and
  waits for another `/update`; repeated quick reboots are reported too, with
  `/rollback` as the way back.

### Signing key for your own fork

```sh
openssl ecparam -name prime256v1 -genkey -noout -out ota-signing-key.pem
openssl ec -in ota-signing-key.pem -pubout          # paste into src/ota_key.h
gh secret set OTA_SIGNING_KEY < ota-signing-key.pem
```

Keep the private key out of the repository. Point `OTA_MANIFEST_URL` (build flag in
`platformio.ini`) at your fork's releases.

## Security notes

- Secrets (Telegram token, passwords) live in the device's flash, not in the code or
  the published firmware. Anyone with physical access to the board can read them.
- Set the page password: hotel and office networks are shared with strangers. The
  page uses plain HTTP, so the password crosses the local network unencrypted.
- The Telegram bot only obeys the chats you allow.

## License

MIT, see [LICENSE](LICENSE).

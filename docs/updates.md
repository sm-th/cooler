# Updates and releases

The device is meant to live somewhere you can't reach with a cable, on a network you
don't control (a flat, a hotel). Updates therefore come over the internet, are pulled
by the device (so NAT doesn't matter), are signed, and never get in the way of the
thermostat.

## Release flow

Commits follow [Conventional Commits](https://www.conventionalcommits.org/):

| Commit | Release |
|---|---|
| `fix: …` | patch, 0.1.2 → 0.1.3 |
| `feat: …` | minor, 0.1.2 → 0.2.0 |
| `feat!: …` or a `BREAKING CHANGE:` footer | major |
| `docs:`, `chore:`, `ci:`, `refactor:`, `test:` | none |

On every push to `master`, [release-please](https://github.com/googleapis/release-please)
keeps a release PR with the next version and the changelog. Merging it tags `vX.Y.Z`
and creates the GitHub release; `.github/workflows/release.yml` then builds that tag,
signs it and attaches `firmware.bin` and `manifest.json`:

```json
{
  "version": "0.1.2",
  "url": "https://github.com/sm-th/cooler/releases/download/v0.1.2/firmware.bin",
  "size": 1470880,
  "sha256": "…",
  "signature": "base64 DER ECDSA P-256 over the SHA-256 of firmware.bin"
}
```

`FW_VERSION` comes from `git describe`, so local builds show something like
`0.1.2-3-gabc1234-dirty`.

## On the device

```mermaid
sequenceDiagram
    participant D as Device
    participant G as GitHub Releases
    participant T as Telegram group
    D->>G: manifest.json (at boot, every 15 min)
    G-->>D: v0.2.0 available
    D->>T: "v0.2.0 is available" [Install update]
    T->>D: tap Install update (or /update)
    D->>G: firmware.bin, streamed into the idle slot (separate task)
    D->>D: SHA-256 and signature check, then switch slot
    D->>D: reboot on probation (3 min self-test)
    D->>T: "Updated to v0.2.0: self-test passed"
```

- **Nothing installs by itself.** New versions are announced; a person taps
  **Install update** or sends `/update`.
- **The thermostat never waits for an update.** It runs alone in `loop()`; the
  download runs in its own task, and Telegram pauses for the minute it takes.
- **Only signed images boot.** The image is written to the idle app slot and made
  bootable only if its SHA-256 matches the manifest and the signature verifies against
  the public key in `src/ota_key.h`.
- **Probation and rollback.** A new image must reach Wi-Fi, the update server and
  Telegram within 3 minutes. If it doesn't, or crashes first, the bootloader returns to
  the previous image and the bot reports what happened. `/rollback` does the same on
  request.
- **Failures are reported, not retried.** A failed download or a crash during one is
  posted to Telegram; nothing retries until someone asks again.

## Signing key

The release key is an ECDSA P-256 pair. The private half lives only in the GitHub
secret `OTA_SIGNING_KEY` (and wherever you keep your backup); the public half is
compiled in from `src/ota_key.h`.

For your own fork:

```sh
openssl ecparam -name prime256v1 -genkey -noout -out ota-signing-key.pem
openssl ec -in ota-signing-key.pem -pubout       # paste into src/ota_key.h
gh secret set OTA_SIGNING_KEY < ota-signing-key.pem
```

and point `OTA_MANIFEST_URL` at your releases (build flag in `platformio.ini`). Keep the
private key out of the repository. Devices running firmware built with one key ignore
releases signed with another.

To sign a build by hand:

```sh
OTA_SIGNING_KEY="$(cat ota-signing-key.pem)" \
  scripts/sign-release.sh .pio/build/esp32dev/firmware.bin v1.2.3 owner/repo > manifest.json
```

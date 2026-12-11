# Contributing

Issues and pull requests are welcome: bug reports, support for more sensors or
boards, better docs, photos of your build.

## The one rule

The thermostat has to keep working no matter what. Changes to networking, Telegram or
updates must not be able to block `loop()` or crash the device; see
[architecture](docs/architecture.md).

## Development

```sh
nix develop                     # or: pip install platformio
pio run -e esp32dev             # build
pio run -e esp32dev -t upload   # flash over USB
pio device monitor              # serial log
COOLER_HOST=<ip> pio run -e lan -t upload   # flash over the local network
```

Test on hardware before opening a PR and describe what you checked. `/status` on the
device shows the firmware version, free heap and `thermostat_ms`.

## Commits and releases

Commit messages follow [Conventional Commits](https://www.conventionalcommits.org/)
(`feat:`, `fix:`, `docs:`, `chore:`, `ci:`, `refactor:`); they decide the next
version. Releases are cut by merging the release PR that release-please keeps open;
see [updates and releases](docs/updates.md).

## Security

Please report vulnerabilities privately through GitHub's *Report a vulnerability*
button rather than in a public issue.

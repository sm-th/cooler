#!/usr/bin/env python3
"""Flipper Zero setup for the AC thermostat, over the USB CLI.

  python flipper.py info                  # firmware must be Unleashed (JS infrared module)
  python flipper.py update <package-dir>  # flash an extracted f7-update-* package
  python flipper.py install               # embed "on"/"off" from the learned remote into ac_relay.js and upload it

Learn the remote on the Flipper first: Infrared -> Learn New Remote, press the AC
remote's power-on button, save the button as "on"; Add Button -> learn power-off
as "off"; save the remote as "AC".
"""
import argparse
import glob
import json
import hashlib
import re
import sys
import time
from pathlib import Path

import serial

PROMPT = b">: "
RELAY_SOURCE = Path(__file__).with_name("flipper") / "ac_relay.js"
RELAY_TARGET = "/ext/apps/Scripts/ac_relay.js"
WRITE_CHUNK = 4096
JS_INFRARED_FORKS = ("Unleashed",)  # Momentum has it only in dev builds as of mntm-012


class Flipper:
    def __init__(self, port):
        self.s = serial.Serial(port, 230400, timeout=1)
        self.s.write(b"\r")
        self._until_prompt()
        time.sleep(0.2)
        self.s.reset_input_buffer()

    def _until_prompt(self, timeout=10):
        buf = b""
        deadline = time.monotonic() + timeout
        while not buf.endswith(PROMPT):
            if time.monotonic() > deadline:
                raise TimeoutError(f"Flipper CLI did not answer; last output: {buf[-300:]!r}")
            buf += self.s.read(self.s.in_waiting or 1)
        return buf

    def run(self, command):
        """Run a CLI command; return its output without the echo and the prompt."""
        self.s.write(command.encode() + b"\r")
        out = self._until_prompt()[: -len(PROMPT)]
        return out.split(b"\r\n", 1)[1] if b"\r\n" in out else b""

    def read_file(self, path):
        out = self.run(f"storage read {path}")
        m = re.match(rb"Size: (\d+)\r\n", out)
        if not m:
            raise FileNotFoundError(f"{path}: {out.decode(errors='replace').strip()}")
        return out[m.end() : m.end() + int(m.group(1))].decode()

    def write_file(self, path, data: bytes):
        self.run(f"storage remove {path}")  # write_chunk appends
        # Older firmware mallocs the whole chunk at once; large chunks crash it.
        for offset in range(0, len(data), WRITE_CHUNK):
            chunk = data[offset : offset + WRITE_CHUNK]
            self.s.write(f"storage write_chunk {path} {len(chunk)}\r".encode())
            self.s.read_until(b"Ready\r\n")
            self.s.write(chunk)
            out = self._until_prompt()
            if b"Storage error" in out:
                raise OSError(out.decode(errors="replace"))


def find_flipper():
    ports = sorted(glob.glob("/dev/cu.usbmodemflip_*"))
    if not ports:
        sys.exit("Flipper Zero not found: connect it by USB and close qFlipper / lab.flipper.net")
    return ports[0]


def device_info(flipper):
    out = flipper.run("info device").decode(errors="replace")
    return dict(re.findall(r"^([\w.]+)\s*:\s*(.*?)\s*$", out, re.M))


def parse_ir(text):
    """Parse a Flipper .ir file into {name: {type, frequency, duty_cycle, data, ...}}."""
    signals, current = {}, None
    for line in text.splitlines():
        if ":" not in line or line.startswith("#"):
            continue
        key, value = (part.strip() for part in line.split(":", 1))
        if key == "name":
            current = signals[value] = {}
        elif current is not None:
            current[key] = value
    return signals


def cmd_info(flipper, args):
    info = device_info(flipper)
    fork = info.get("firmware.origin.fork", "?")
    print(f"{info.get('hardware.name', '?')}: {fork} {info.get('firmware.version', '?')}")
    if fork not in JS_INFRARED_FORKS:
        sys.exit(f"firmware '{fork}' has no JS infrared module; install Unleashed")


def cmd_update(flipper, args):
    package = Path(args.package)
    if not (package / "update.fuf").is_file():
        sys.exit(f"{package} is not an extracted update package (no update.fuf)")
    target = f"/ext/update/{package.name}"
    flipper.run("storage mkdir /ext/update")
    flipper.run(f"storage mkdir {target}")
    for f in sorted(package.iterdir()):
        data = f.read_bytes()
        print(f"uploading {f.name} ({len(data)} bytes)", flush=True)
        flipper.write_file(f"{target}/{f.name}", data)
        remote_md5 = flipper.run(f"storage md5 {target}/{f.name}").decode().strip()
        if remote_md5 != hashlib.md5(data).hexdigest():
            sys.exit(f"{f.name}: checksum mismatch after upload ({remote_md5})")
    flipper.s.write(f"update install {target}/update.fuf\r".encode())
    try:  # on success the Flipper reboots into the updater and the port disappears
        out = flipper._until_prompt(timeout=15)
        sys.exit(f"update rejected: {out.decode(errors='replace').strip()}")
    except serial.SerialException:
        print("Flipper rebooted into the updater; wait for its home screen (a few minutes)")


def cmd_install(flipper, args):
    relay = {}
    for name in ("on", "off"):
        path = getattr(args, name)
        signals = parse_ir(flipper.read_file(path))
        # A button named "on"/"off", or the only button of a single-signal remote.
        sig = signals.get(name) or (next(iter(signals.values())) if len(signals) == 1 else None)
        if sig is None:
            sys.exit(f"{path} has no button '{name}' (found: {', '.join(signals) or 'none'})")
        if sig.get("type") != "raw":
            sys.exit(f"'{name}' was decoded as {sig.get('protocol')}, expected a raw AC signal")
        relay[name] = {
            "frequency": int(sig["frequency"]),
            "dutyCycle": float(sig["duty_cycle"]),
            "data": [int(x) for x in sig["data"].split()],
        }
        print(f"{name}: {len(relay[name]['data'])} samples @ {relay[name]['frequency']} Hz")
    script = RELAY_SOURCE.read_text().replace("__SIGNALS__", json.dumps(relay))
    flipper.run("storage mkdir /ext/apps/Scripts")
    flipper.write_file(RELAY_TARGET, script.encode())
    if flipper.read_file(RELAY_TARGET) != script:
        sys.exit(f"verification of {RELAY_TARGET} failed")
    print(f"installed {RELAY_TARGET}: Flipper -> Apps -> Scripts -> ac_relay")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", help="Flipper serial port (default: autodetect)")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info").set_defaults(fn=cmd_info)
    update = sub.add_parser("update")
    update.add_argument("package", help="extracted update package dir, e.g. f7-update-unlshd-097")
    update.set_defaults(fn=cmd_update)
    install = sub.add_parser("install")
    install.add_argument("--on", default="/ext/infrared/AC.ir", help="remote file with the power-on signal")
    install.add_argument("--off", default="/ext/infrared/AC.ir", help="remote file with the power-off signal")
    install.set_defaults(fn=cmd_install)
    args = p.parse_args()
    args.fn(Flipper(args.port or find_flipper()), args)


if __name__ == "__main__":
    main()

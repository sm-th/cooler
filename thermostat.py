#!/usr/bin/env python3
"""Room thermostat.

ESP32 + DHT11 reports room temperature over USB serial; a Flipper Zero on USB
replays the AC remote's IR signals through its CLI (`ir rx raw` / `ir tx RAW`).

  python thermostat.py learn on      # point the AC remote at the Flipper, press "on"
  python thermostat.py learn off
  python thermostat.py send on       # check the AC reacts
  python thermostat.py run --on-above 27 --off-below 25
"""
import argparse
import glob
import json
import os
import re
import statistics
import subprocess
import sys
import time
from collections import deque
from pathlib import Path

import serial

SIGNALS_FILE = Path(__file__).with_name("signals.json")
FLIPPER_PROMPT = b">: "
FLIPPER_MAX_SAMPLES = 512  # `ir tx RAW` limit in the Flipper firmware
IR_CARRIER_HZ = 38000      # `ir rx raw` does not report the carrier; 38 kHz is the AC norm
IR_DUTY_PERCENT = 33
READING = re.compile(rb"^T (-?\d+(?:\.\d+)?) H")


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def find_port(pattern, what):
    ports = sorted(glob.glob(pattern))
    if not ports:
        sys.exit(f"{what} not found: no {pattern}")
    return ports[0]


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
        while not buf.endswith(FLIPPER_PROMPT):
            if time.monotonic() > deadline:
                raise TimeoutError(f"Flipper CLI did not answer; last output: {buf[-300:]!r}")
            buf += self.s.read(self.s.in_waiting or 1)
        return buf

    def learn(self, timeout=60):
        self.s.write(b"ir rx raw\r")
        deadline = time.monotonic() + timeout
        timings = None
        try:
            while timings is None:
                if time.monotonic() > deadline:
                    raise TimeoutError("no IR signal received")
                if self.s.readline().startswith(b"RAW,"):
                    self.s.timeout = 5
                    timings = [int(x) for x in self.s.read_until(b"\r\n").split()]
        finally:
            self.s.timeout = 1
            self.s.write(b"\x03")
            self._until_prompt()
        return timings

    def send(self, timings):
        cmd = f"ir tx RAW F:{IR_CARRIER_HZ} DC:{IR_DUTY_PERCENT} {' '.join(map(str, timings))}\r"
        self.s.write(cmd.encode())
        out = self._until_prompt()
        if b"Wrong arguments" in out:
            raise RuntimeError("Flipper rejected the IR signal")


class Thermometer:
    def __init__(self, port):
        self.s = serial.Serial(port, 115200, timeout=10)  # opening resets the ESP32

    def read(self):
        while True:
            line = self.s.readline()
            if not line:
                raise TimeoutError("no data from the ESP32 thermometer")
            if m := READING.match(line):
                return float(m.group(1))
            log(f"esp32: {line.decode(errors='replace').strip()}")


def load_signals():
    return json.loads(SIGNALS_FILE.read_text()) if SIGNALS_FILE.exists() else {}


def cmd_learn(args):
    flipper = Flipper(args.flipper)
    log(f"point the AC remote at the Flipper's IR window and press '{args.name}'")
    timings = flipper.learn()
    if len(timings) > FLIPPER_MAX_SAMPLES:
        sys.exit(f"signal has {len(timings)} samples, Flipper CLI can send at most {FLIPPER_MAX_SAMPLES}")
    signals = load_signals()
    signals[args.name] = timings
    SIGNALS_FILE.write_text(json.dumps(signals))
    log(f"saved '{args.name}': {len(timings)} samples")


def cmd_send(args):
    signals = load_signals()
    if args.name not in signals:
        sys.exit(f"'{args.name}' not learned yet: python thermostat.py learn {args.name}")
    Flipper(args.flipper).send(signals[args.name])
    log(f"sent '{args.name}'")


def cmd_run(args):
    if args.on_above <= args.off_below:
        sys.exit("--on-above must be greater than --off-below")
    signals = load_signals()
    missing = {"on", "off"} - signals.keys()
    if missing:
        sys.exit(f"learn these signals first: {', '.join(sorted(missing))}")
    if sys.platform == "darwin":  # keep the Mac awake while we run
        subprocess.Popen(["caffeinate", "-i", "-w", str(os.getpid())])

    flipper = Flipper(args.flipper)
    thermometer = Thermometer(args.esp)
    recent = deque(maxlen=5)  # median filter against DHT11 glitches
    state = None              # unknown until we send something
    off_since = float("-inf")
    log(f"on at >= {args.on_above}°C, off at <= {args.off_below}°C, min off time {args.min_off}s")

    while True:
        recent.append(thermometer.read())
        temp = statistics.median(recent)
        want = "on" if temp >= args.on_above else "off" if temp <= args.off_below else state
        if want == state:
            log(f"{temp:.1f}°C, AC {state or 'unknown'}")
            continue
        if want == "on" and time.monotonic() - off_since < args.min_off:
            log(f"{temp:.1f}°C, waiting for compressor rest before turning on")
            continue
        flipper.send(signals[want])
        state = want
        if want == "off":
            off_since = time.monotonic()
        log(f"{temp:.1f}°C, AC -> {want}")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--flipper", default=None, help="Flipper serial port (default: autodetect)")
    p.add_argument("--esp", default=None, help="ESP32 serial port (default: autodetect)")
    sub = p.add_subparsers(dest="cmd", required=True)
    for name, fn in (("learn", cmd_learn), ("send", cmd_send)):
        sp = sub.add_parser(name)
        sp.add_argument("name", choices=["on", "off"])
        sp.set_defaults(fn=fn)
    run = sub.add_parser("run")
    run.add_argument("--on-above", type=float, required=True, help="turn the AC on at this °C")
    run.add_argument("--off-below", type=float, required=True, help="turn the AC off at this °C")
    run.add_argument("--min-off", type=int, default=180, help="seconds the AC stays off before restarting")
    run.set_defaults(fn=cmd_run)
    args = p.parse_args()
    if args.flipper is None:
        args.flipper = find_port("/dev/cu.usbmodemflip_*", "Flipper Zero")
    if args.cmd == "run" and args.esp is None:
        args.esp = find_port("/dev/cu.usbserial-*", "ESP32")
    args.fn(args)


if __name__ == "__main__":
    main()

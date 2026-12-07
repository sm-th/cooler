// AC IR relay for the ESP32 thermostat (Unleashed firmware: JS "infrared" module).
// Wiring: Flipper pin 13 (TX) -> ESP32 GPIO 16, pin 14 (RX) <- ESP32 GPIO 17, GND <-> GND.
// The ESP32 sends "on" / "off" lines; we transmit the learned IR signal and answer "ok <cmd>".
// SIGNALS is filled in by `python flipper.py install` from the learned remote.
checkSdkFeatures(["infrared-send"]);
let serial = require("serial");
let infrared = require("infrared");

let SIGNALS = __SIGNALS__;

serial.setup("usart", 115200);
serial.write("\n"); // the first byte after setup can be garbled; keep it off the first ack line
print("AC relay ready, waiting for ESP32");

while (true) {
  let cmd = serial.readln(1000); // timeout is mandatory here; undefined when nothing arrived
  if (cmd !== "on" && cmd !== "off") {
    continue;
  }
  let s = SIGNALS[cmd];
  infrared.sendRawSignal(s.data, true, { frequency: s.frequency, dutyCycle: s.dutyCycle });
  serial.write("ok " + cmd + "\n");
  print("AC " + cmd);
}

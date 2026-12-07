// Room thermostat. Reads a DHT11 and tells the Flipper Zero (running
// flipper/ac_relay.js) over UART to send the AC remote's "on"/"off" IR signal.
// The Flipper answers "ok on" / "ok off" after transmitting; unacknowledged
// commands are retried. Status is logged on the USB serial port.
#include <Arduino.h>
#include <DHT.h>
#include <algorithm>

constexpr uint8_t kDhtPin = 4;        // DHT11 S
constexpr uint8_t kFlipperRxPin = 16; // <- Flipper pin 13 (TX)
constexpr uint8_t kFlipperTxPin = 17; // -> Flipper pin 14 (RX)
constexpr uint32_t kFlipperBaud = 115200;

// Thresholds come from platformio.ini build_flags so each env can set its own.
constexpr float kOnAtC = AC_ON_AT_C;    // AC on when the room reaches this
constexpr float kOffAtC = AC_OFF_AT_C;  // AC off when the room cools down to this
constexpr uint32_t kMinOffMs = AC_MIN_OFF_S * 1000UL;  // compressor rest before restarting
constexpr uint32_t kReadIntervalMs = 2000;     // DHT11 needs >= 1 s between reads
constexpr uint32_t kRetryMs = 10 * 1000;       // resend until the Flipper acknowledges
constexpr size_t kWindow = 5;                  // median filter against DHT11 glitches

enum class Ac { Unknown, On, Off };

DHT dht(kDhtPin, DHT11);
float readings[kWindow];
size_t readingCount = 0;
size_t nextReading = 0;
uint32_t lastReadAt = 0;

Ac wanted = Ac::Unknown;     // what the thermostat decided
Ac confirmed = Ac::Unknown;  // what the Flipper reported it sent
uint32_t lastSentAt = 0;
uint32_t offSince = 0;
bool everOff = false;

const char* name(Ac s) {
  return s == Ac::On ? "on" : s == Ac::Off ? "off" : "unknown";
}

float median() {
  float sorted[kWindow];
  for (size_t i = 0; i < readingCount; ++i) {  // insertion sort, n <= kWindow
    size_t j = i;
    for (; j > 0 && sorted[j - 1] > readings[i]; --j) sorted[j] = sorted[j - 1];
    sorted[j] = readings[i];
  }
  return sorted[readingCount / 2];
}

void sendWanted() {
  Serial2.printf("%s\n", name(wanted));
  lastSentAt = millis();
  Serial.printf("-> flipper: %s\n", name(wanted));
}

void readFlipper() {
  static String line;
  while (Serial2.available()) {
    char c = Serial2.read();
    if (c != '\n' && c != '\r') {
      if (line.length() < 32) line += c;
      continue;
    }
    if (line == "ok on") {
      confirmed = Ac::On;
    } else if (line == "ok off") {
      confirmed = Ac::Off;
      offSince = millis();
      everOff = true;
    }
    if (line.length()) Serial.printf("<- flipper: %s\n", line.c_str());
    line = "";
  }
}

// Test hook on the USB serial port: "temp 33" makes the thermostat act on 33 C
// instead of the sensor, "temp auto" returns to the DHT11.
float simulatedTemp = NAN;

void readUsb() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') {
      if (line.length() < 32) line += c;
      continue;
    }
    if (line == "temp auto") {
      simulatedTemp = NAN;
      Serial.println("using DHT11");
    } else if (line.startsWith("temp ")) {
      simulatedTemp = line.substring(5).toFloat();
      Serial.printf("simulating %.1f C\n", simulatedTemp);
    }
    line = "";
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(kFlipperBaud, SERIAL_8N1, kFlipperRxPin, kFlipperTxPin);
  dht.begin();
  Serial.printf("thermostat: on at %.1f C, off at %.1f C\n", kOnAtC, kOffAtC);
}

void loop() {
  readFlipper();
  readUsb();
  uint32_t now = millis();

  if (wanted != Ac::Unknown && wanted != confirmed && now - lastSentAt >= kRetryMs) {
    sendWanted();
  }
  if (now - lastReadAt < kReadIntervalMs) return;
  lastReadAt = now;

  float t = dht.readTemperature();
  if (isnan(t)) {
    Serial.println("ERR dht read failed");
    return;
  }
  readings[nextReading] = t;
  nextReading = (nextReading + 1) % kWindow;
  readingCount = std::min(readingCount + 1, kWindow);
  float temp = isnan(simulatedTemp) ? median() : simulatedTemp;

  Ac target = temp >= kOnAtC ? Ac::On : temp <= kOffAtC ? Ac::Off : wanted;
  if (target == Ac::On && everOff && now - offSince < kMinOffMs) {
    Serial.printf("T %.1f, compressor resting %lus more\n", temp,
                  (kMinOffMs - (now - offSince)) / 1000);
    return;
  }
  if (target != wanted) {
    wanted = target;
    sendWanted();
  }
  Serial.printf("T %.1f, AC wanted %s, confirmed %s\n", temp, name(wanted), name(confirmed));
}

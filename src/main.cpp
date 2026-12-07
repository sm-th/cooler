// Room thermometer: prints "T <celsius> H <percent>" every 2 s over USB serial.
// The thermostat logic and IR control live in thermostat.py on the host.
#include <Arduino.h>
#include <DHT.h>

constexpr uint8_t kDhtPin = 4;            // DHT11 module S/OUT
constexpr uint32_t kReadIntervalMs = 2000;  // DHT11 needs >= 1 s between reads

DHT dht(kDhtPin, DHT11);

void setup() {
  Serial.begin(115200);
  dht.begin();
}

void loop() {
  delay(kReadIntervalMs);
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t) || isnan(h)) {
    Serial.println("ERR dht read failed");
    return;
  }
  Serial.printf("T %.1f H %.1f\n", t, h);
}

// Room thermostat. Reads a DHT11 and tells the Flipper Zero (running
// flipper/ac_relay.js) over UART to send the AC remote's "on"/"off" IR signal.
// The Flipper answers "ok on" / "ok off" after transmitting; unacknowledged
// commands are retried.
//
// Wi-Fi: joins WIFI_SSID / WIFI_PASSWORD from secrets.ini when built with them;
// otherwise, or when that network is unreachable, it opens the access point
// "cooler-setup" to pick a network from a phone. Then http://cooler.local/ (or
// the IP shown on the Flipper / USB log) shows the status and lets you change
// the thresholds, which are kept across reboots.
#include <Arduino.h>
#include <DHT.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <algorithm>

constexpr uint8_t kDhtPin = 4;        // DHT11 S
constexpr uint8_t kFlipperRxPin = 16; // <- Flipper pin 13 (TX)
constexpr uint8_t kFlipperTxPin = 17; // -> Flipper pin 14 (RX)
constexpr uint32_t kFlipperBaud = 115200;

constexpr float kDefaultOnAtC = 27.4;
constexpr float kDefaultOffAtC = 26.6;
constexpr float kMinThresholdC = 16.0;
constexpr float kMaxThresholdC = 40.0;
constexpr float kMinGapC = 0.5;  // this DHT11 reports tenths; a smaller gap would flap on noise

constexpr uint32_t kMinOffMs = 3 * 60 * 1000;  // compressor rest before restarting
constexpr uint32_t kReadIntervalMs = 2000;     // DHT11 needs >= 1 s between reads
constexpr uint32_t kRetryMs = 10 * 1000;       // resend until the Flipper acknowledges
constexpr uint32_t kAnnounceMs = 60 * 1000;    // repeat the IP to the Flipper screen
constexpr size_t kWindow = 5;                  // median filter against DHT11 glitches
constexpr const char* kHostname = "cooler";
constexpr const char* kSetupAp = "cooler-setup";

enum class Ac { Unknown, On, Off };

DHT dht(kDhtPin, DHT11);
Preferences prefs;
WiFiManager wifiManager;
WebServer server(80);
bool serverStarted = false;
uint32_t lastAnnounceAt = 0;

float onAtC = kDefaultOnAtC;   // AC on when the room reaches this
float offAtC = kDefaultOffAtC; // AC off when the room cools down to this

float readings[kWindow];
size_t readingCount = 0;
size_t nextReading = 0;
uint32_t lastReadAt = 0;
float roomTemp = NAN;
float roomHumidity = NAN;

Ac wanted = Ac::Unknown;     // what the thermostat decided
Ac confirmed = Ac::Unknown;  // what the Flipper reported it sent
uint32_t lastSentAt = 0;
uint32_t offSince = 0;
bool everOff = false;

// Test hook on the USB serial port: "temp 33" makes the thermostat act on 33 C
// instead of the sensor, "temp auto" returns to the DHT11.
float simulatedTemp = NAN;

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

uint32_t restingSecondsLeft(uint32_t now) {
  if (!everOff || now - offSince >= kMinOffMs) return 0;
  return (kMinOffMs - (now - offSince)) / 1000;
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

// ---- web UI ----

const char kPage[] PROGMEM = R"html(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Air conditioner</title>
<style>
body{font-family:system-ui,sans-serif;max-width:420px;margin:24px auto;padding:0 16px}
.t{font-size:56px;font-weight:600}.m{color:#666}
label{display:block;margin:12px 0 4px}input{font-size:20px;width:100%;box-sizing:border-box;padding:6px}
button{margin-top:16px;font-size:20px;width:100%;padding:10px}#msg{margin-top:12px}
</style></head><body>
<div class="t" id="temp">—</div>
<div class="m">humidity <span id="hum">—</span>%</div>
<p>AC: <b id="ac">—</b> <span class="m" id="rest"></span></p>
<form id="f">
<label>Turn on at, °C</label><input name="on" id="on" type="number" step="0.1">
<label>Turn off at, °C</label><input name="off" id="off" type="number" step="0.1">
<button>Save</button>
</form>
<div id="msg"></div>
<script>
const ac={on:"on",off:"off",unknown:"unknown"};
let loaded=false;
async function poll(){
  try{
    const s=await (await fetch("/status")).json();
    temp.textContent=s.temp==null?"—":s.temp.toFixed(1)+" °C";
    hum.textContent=s.humidity==null?"—":s.humidity.toFixed(0);
    let a=ac[s.confirmed];
    if(s.wanted!==s.confirmed) a+=" → "+ac[s.wanted]+" (sending)";
    document.getElementById("ac").textContent=a;
    rest.textContent=s.resting_s?"compressor rest "+s.resting_s+" s":"";
    if(!loaded){on.value=s.on;off.value=s.off;loaded=true;}
  }catch(e){}
}
f.onsubmit=async e=>{
  e.preventDefault();
  const r=await fetch("/settings",{method:"POST",body:new URLSearchParams(new FormData(f))});
  msg.textContent=r.ok?"Saved":await r.text();
  poll();
};
poll();setInterval(poll,3000);
</script></body></html>)html";

String jsonNumber(float v) {
  return isnan(v) ? String("null") : String(v, 1);
}

void handleStatus() {
  String json = "{\"temp\":" + jsonNumber(roomTemp) +
                ",\"humidity\":" + jsonNumber(roomHumidity) +
                ",\"wanted\":\"" + name(wanted) + "\"" +
                ",\"confirmed\":\"" + name(confirmed) + "\"" +
                ",\"on\":" + String(onAtC, 1) +
                ",\"off\":" + String(offAtC, 1) +
                ",\"resting_s\":" + String(restingSecondsLeft(millis())) + "}";
  server.send(200, "application/json", json);
}

void handleSettings() {
  float on = server.arg("on").toFloat();
  float off = server.arg("off").toFloat();
  if (!server.hasArg("on") || !server.hasArg("off") || off < kMinThresholdC ||
      on > kMaxThresholdC || on - off < kMinGapC) {
    server.send(400, "text/plain; charset=utf-8",
                String("Need ") + String(kMinThresholdC, 0) + " ≤ off, on ≤ " +
                    String(kMaxThresholdC, 0) + ", on − off ≥ " + String(kMinGapC, 1) + " °C");
    return;
  }
  onAtC = on;
  offAtC = off;
  prefs.putFloat("on", onAtC);
  prefs.putFloat("off", offAtC);
  Serial.printf("thresholds set: on at %.1f C, off at %.1f C\n", onAtC, offAtC);
  server.send(204);
}

void serviceWifi() {
  wifiManager.process();
  if (WiFi.status() != WL_CONNECTED) return;
  if (!serverStarted) {
    server.on("/", [] { server.send_P(200, "text/html; charset=utf-8", kPage); });
    server.on("/status", handleStatus);
    server.on("/settings", HTTP_POST, handleSettings);
    server.begin();
    MDNS.begin(kHostname);
    MDNS.addService("http", "tcp", 80);
    serverStarted = true;
  }
  server.handleClient();
  uint32_t now = millis();
  if (lastAnnounceAt == 0 || now - lastAnnounceAt >= kAnnounceMs) {
    String ip = WiFi.localIP().toString();
    Serial.printf("web: http://%s/ or http://%s.local/\n", ip.c_str(), kHostname);
    Serial2.printf("ip %s\n", ip.c_str());  // shown on the Flipper screen
    lastAnnounceAt = now;
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(kFlipperBaud, SERIAL_8N1, kFlipperRxPin, kFlipperTxPin);
  dht.begin();

  prefs.begin("cooler");
  onAtC = prefs.getFloat("on", kDefaultOnAtC);
  offAtC = prefs.getFloat("off", kDefaultOffAtC);
  Serial.printf("thermostat: on at %.1f C, off at %.1f C\n", onAtC, offAtC);

  WiFi.setHostname(kHostname);
  wifiManager.setConfigPortalBlocking(false);  // the thermostat must keep running without Wi-Fi
  wifiManager.setTitle("Air conditioner");
#if defined(WIFI_SSID) && defined(WIFI_PASSWORD)
  wifiManager.preloadWiFi(WIFI_SSID, WIFI_PASSWORD);
#endif
  if (!wifiManager.autoConnect(kSetupAp)) {
    Serial.printf("wifi: join the '%s' network to set up Wi-Fi\n", kSetupAp);
  }
}

void loop() {
  readFlipper();
  readUsb();
  serviceWifi();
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
  roomHumidity = dht.readHumidity();  // same sensor frame, no extra wait
  readings[nextReading] = t;
  nextReading = (nextReading + 1) % kWindow;
  readingCount = std::min(readingCount + 1, kWindow);
  float temp = isnan(simulatedTemp) ? median() : simulatedTemp;
  roomTemp = temp;

  Ac target = temp >= onAtC ? Ac::On : temp <= offAtC ? Ac::Off : wanted;
  if (target == Ac::On && restingSecondsLeft(now)) {
    Serial.printf("T %.1f, compressor resting %lus more\n", temp, restingSecondsLeft(now));
    return;
  }
  if (target != wanted) {
    wanted = target;
    sendWanted();
  }
  Serial.printf("T %.1f, AC wanted %s, confirmed %s\n", temp, name(wanted), name(confirmed));
}

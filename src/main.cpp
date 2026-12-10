// Room thermostat. Reads a DHT11 and switches the AC by replaying its remote's
// "on"/"off" IR signal, through one of two transmitters (chosen on the web page):
//  - Flipper Zero running flipper/ac_relay.js, over UART; it answers "ok on" /
//    "ok off" after transmitting and unacknowledged commands are retried;
//  - an IR LED module on the ESP32, with signals learned from the remote through
//    an IR receiver module (no acknowledgement: IR is one-way).
//
// Wi-Fi: joins WIFI_SSID / WIFI_PASSWORD from secrets.ini when built with them;
// otherwise, or when that network is unreachable, it opens the access point
// "cooler-setup" to pick a network from a phone. Then http://cooler.local/ (or
// the IP shown on the Flipper / USB log) shows the status and lets you change
// the thresholds, the automation switch and the night schedule, all kept across
// reboots. Local time comes from NTP.
#include <Arduino.h>
#include <IRrecv.h>
#include <IRremoteESP8266.h>
#include <IRsend.h>
#include <IRutils.h>
#include <Update.h>
#include <DHT.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <algorithm>

constexpr uint8_t kDhtPin = 4;          // DHT11 DAT
constexpr uint8_t kFlipperRxPin = 16;   // RX2 <- Flipper pin 13 (TX)
constexpr uint8_t kFlipperTxPin = 17;   // TX2 -> Flipper pin 14 (RX)
constexpr uint32_t kFlipperBaud = 115200;
constexpr uint8_t kIrTxPin = 18;        // IR LED module S
constexpr uint8_t kIrRxPin = 19;        // IR receiver module S
constexpr uint16_t kIrCaptureSize = 1024;  // AC frames are long
constexpr uint8_t kIrFrameGapMs = 50;      // AC frames have longer gaps than TV remotes
constexpr uint16_t kIrCarrierKhz = 38;
constexpr uint32_t kLearnMs = 2 * 60 * 1000;  // how long each learn step waits for a press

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
constexpr uint32_t kManualMs = 30 * 60 * 1000; // a web on/off overrides the thermostat this long
constexpr const char* kHostname = "cooler";
constexpr const char* kSetupAp = "cooler-setup";
constexpr const char* kTimezone = "UTC0";  // POSIX TZ (no DST)

enum class Ac { Unknown, On, Off };
enum class Transmitter { Flipper, IrLed };

DHT dht(kDhtPin, DHT11);
Preferences prefs;
WiFiManager wifiManager;
WebServer server(80);
bool serverStarted = false;
uint32_t lastAnnounceAt = 0;
IRsend irsend(kIrTxPin);
IRrecv irrecv(kIrRxPin, kIrCaptureSize, kIrFrameGapMs, true);
decode_results irResult;
std::vector<uint16_t> irSignal[2];  // [0] = on, [1] = off; raw mark/space timings in µs
Ac learning = Ac::Unknown;           // which signal the next capture is stored as
uint32_t learnSince = 0;
String lastIrSeen = "nothing yet";   // summary of the last captured IR frame

float onAtC = kDefaultOnAtC;   // AC on when the room reaches this
float offAtC = kDefaultOffAtC; // AC off when the room cools down to this
bool automation = true;       // false: the thermostat leaves the AC alone
bool scheduleOn = true;       // true: thermostat only between startMin and endMin
uint16_t startMin = 0;        // minutes since local midnight; default 00:00-12:00
uint16_t endMin = 12 * 60;
Transmitter transmitter = Transmitter::Flipper;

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
Ac manual = Ac::Unknown;     // web override; Unknown = thermostat decides
uint32_t manualSince = 0;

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

uint32_t manualSecondsLeft(uint32_t now) {
  if (manual == Ac::Unknown || now - manualSince >= kManualMs) return 0;
  return (kManualMs - (now - manualSince)) / 1000;
}

// Minutes since local midnight, or -1 until NTP has synced.
int localMinutes() {
  struct tm tm;
  if (!getLocalTime(&tm, 0)) return -1;
  return tm.tm_hour * 60 + tm.tm_min;
}

enum class Window { Unknown, In, Out };

// Unknown until NTP has synced: with a schedule set, nothing is decided blind.
Window scheduleWindow(int minutes) {
  if (!scheduleOn) return Window::In;
  if (minutes < 0) return Window::Unknown;
  bool in = startMin <= endMin ? minutes >= startMin && minutes < endMin
                               : minutes >= startMin || minutes < endMin;  // crosses midnight
  return in ? Window::In : Window::Out;
}

const char* name(Window w) {
  return w == Window::In ? "in" : w == Window::Out ? "out" : "unknown";
}

String hhmm(int minutes) {
  char buf[24];  // sized for any int so the compiler can prove no truncation
  snprintf(buf, sizeof buf, "%02d:%02d", minutes / 60, minutes % 60);
  return buf;
}

bool parseHhmm(const String& s, uint16_t& out) {
  if (s.length() != 5 || s[2] != ':') return false;
  int h = s.substring(0, 2).toInt(), m = s.substring(3).toInt();
  if (!isDigit(s[0]) || !isDigit(s[1]) || !isDigit(s[3]) || !isDigit(s[4]) || h > 23 || m > 59)
    return false;
  out = h * 60 + m;
  return true;
}

const char* name(Transmitter t) {
  return t == Transmitter::IrLed ? "ir" : "flipper";
}

std::vector<uint16_t>& signalFor(Ac s) {
  return irSignal[s == Ac::On ? 0 : 1];
}

const char* signalKey(Ac s) {
  return s == Ac::On ? "ir_on" : "ir_off";
}

void loadSignal(Ac s) {
  std::vector<uint16_t>& sig = signalFor(s);
  sig.resize(prefs.getBytesLength(signalKey(s)) / sizeof(uint16_t));
  if (!sig.empty()) prefs.getBytes(signalKey(s), sig.data(), sig.size() * sizeof(uint16_t));
}

// Returns false when that signal has not been learned yet.
bool sendIr(Ac s) {
  const std::vector<uint16_t>& sig = signalFor(s);
  if (sig.empty()) return false;
  irrecv.disableIRIn();  // don't capture our own transmission
  irsend.sendRaw(sig.data(), sig.size(), kIrCarrierKhz);
  irrecv.enableIRIn();
  return true;
}

void markConfirmed(Ac s) {
  confirmed = s;
  if (s == Ac::Off) {
    offSince = millis();
    everOff = true;
  }
}

void sendWanted() {
  lastSentAt = millis();
  if (transmitter == Transmitter::Flipper) {
    Serial2.printf("%s\n", name(wanted));
    Serial.printf("-> flipper: %s\n", name(wanted));
    return;
  }
  if (sendIr(wanted)) {
    markConfirmed(wanted);  // nothing can confirm an IR LED; assume it was seen
    Serial.printf("-> ir led: %s\n", name(wanted));
  } else {
    Serial.printf("ir led: '%s' not learned, nothing sent\n", name(wanted));
  }
}

// Captures from the IR receiver: shown on the page, and stored when learning.
void readIr() {
  uint32_t now = millis();
  if (learning != Ac::Unknown && now - learnSince >= kLearnMs) {
    Serial.printf("ir learn '%s': timed out\n", name(learning));
    learning = Ac::Unknown;
  }
  if (!irrecv.decode(&irResult)) return;
  uint16_t length = getCorrectedRawLength(&irResult);
  lastIrSeen = typeToString(irResult.decode_type, irResult.repeat) + ", " +
               String(irResult.bits) + " bits, " + String(length) + " timings";
  Serial.printf("ir seen: %s\n", lastIrSeen.c_str());
  if (learning == Ac::Unknown || irResult.repeat || length < 16) {
    irrecv.resume();
    return;
  }
  uint16_t* raw = resultToRawArray(&irResult);
  std::vector<uint16_t>& sig = signalFor(learning);
  sig.assign(raw, raw + length);
  delete[] raw;
  prefs.putBytes(signalKey(learning), sig.data(), sig.size() * sizeof(uint16_t));
  Serial.printf("ir learn '%s': stored %u timings\n", name(learning), length);
  // One learn session takes two presses: first ON, then OFF, each with its own timeout.
  learning = learning == Ac::On ? Ac::Off : Ac::Unknown;
  learnSince = millis();
  irrecv.resume();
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
      markConfirmed(Ac::On);
    } else if (line == "ok off") {
      markConfirmed(Ac::Off);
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
input[type=checkbox]{width:auto;margin-right:8px}.row{display:flex;gap:8px}
button{margin-top:16px;font-size:20px;width:100%;padding:10px}#msg{margin-top:12px}
</style></head><body>
<div class="t" id="temp">—</div>
<div class="m">humidity <span id="hum">—</span>%</div>
<p>AC: <b id="ac">—</b> <span class="m" id="rest"></span></p>
<p class="m"><span id="mode"></span> · <span id="clock"></span></p>
<div style="display:flex;gap:8px">
<button type="button" onclick="cmd('on')">Turn on</button>
<button type="button" onclick="cmd('off')">Turn off</button>
<button type="button" onclick="cmd('auto')">Auto</button>
</div>
<form id="f">
<label><input type="checkbox" name="automation" id="automation">Automation enabled</label>
<label>Turn on at, °C</label><input name="on" id="on" type="number" step="0.1">
<label>Turn off at, °C</label><input name="off" id="off" type="number" step="0.1">
<label><input type="checkbox" name="schedule" id="schedule">Auto-on only during these hours (auto-off works all day)</label>
<div class="row"><input name="start" id="start" type="time"><input name="end" id="end" type="time"></div>
<button>Save</button>
</form>
<div id="msg"></div>
<h3>IR module</h3>
<p class="m">Sends through: <b id="tx">—</b>. Learned on: <span id="lon">—</span>, off: <span id="loff">—</span>.</p>
<p class="m">Last seen by the receiver: <span id="seen">—</span> <b id="learning"></b></p>
<div class="row">
<button type="button" onclick="ir('learn')">Learn: press ON, then OFF on the remote</button>
</div>
<div class="row">
<button type="button" onclick="ir('test_on')">Test ON via LED</button>
<button type="button" onclick="ir('test_off')">Test OFF via LED</button>
</div>
<div class="row">
<button type="button" onclick="ir('use_flipper')">Use Flipper</button>
<button type="button" onclick="ir('use_ir')">Use IR LED</button>
</div>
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
    mode.textContent=s.manual_s?"manual for "+Math.ceil(s.manual_s/60)+" more min, then auto"
      :!s.automation?"automation off"
      :s.window==="out"?"auto-off only; auto-on from "+s.start
      :s.window==="unknown"?"auto-off only until the clock syncs"
      :"auto-on and auto-off";
    clock.textContent=s.time==null?"clock not synced":"time "+s.time;
    tx.textContent=s.transmitter==="ir"?"IR LED":"Flipper";
    lon.textContent=s.ir_on?s.ir_on+" timings":"not learned";
    loff.textContent=s.ir_off?s.ir_off+" timings":"not learned";
    seen.textContent=s.ir_seen;
    learning.textContent=s.learning==="unknown"?"":"— press "+s.learning.toUpperCase()+" on the AC remote now";
    if(!loaded){
      on.value=s.on;off.value=s.off;automation.checked=s.automation;
      schedule.checked=s.schedule;start.value=s.start;end.value=s.end;loaded=true;
    }
  }catch(e){}
}
async function send(url,body,ok){
  const r=await fetch(url,{method:"POST",body:new URLSearchParams(body)});
  msg.textContent=r.ok?ok:await r.text();
  poll();
}
function cmd(s){send("/ac",{state:s},s==="auto"?"Back to auto":"Sending "+s);}
function ir(a){send("/ir",{action:a},"OK: "+a.replace("_"," "));}
f.onsubmit=e=>{e.preventDefault();send("/settings",new FormData(f),"Saved");};
poll();setInterval(poll,3000);
</script></body></html>)html";

String jsonNumber(float v) {
  return isnan(v) ? String("null") : String(v, 1);
}

void handleStatus() {
  int minutes = localMinutes();
  String json = "{\"temp\":" + jsonNumber(roomTemp) +
                ",\"humidity\":" + jsonNumber(roomHumidity) +
                ",\"wanted\":\"" + name(wanted) + "\"" +
                ",\"confirmed\":\"" + name(confirmed) + "\"" +
                ",\"transmitter\":\"" + name(transmitter) + "\"" +
                ",\"ir_on\":" + String(irSignal[0].size()) +
                ",\"ir_off\":" + String(irSignal[1].size()) +
                ",\"learning\":\"" + name(learning) + "\"" +
                ",\"ir_seen\":\"" + lastIrSeen + "\"" +
                ",\"on\":" + String(onAtC, 1) +
                ",\"off\":" + String(offAtC, 1) +
                ",\"resting_s\":" + String(restingSecondsLeft(millis())) +
                ",\"manual_s\":" + String(manualSecondsLeft(millis())) +
                ",\"automation\":" + (automation ? "true" : "false") +
                ",\"schedule\":" + (scheduleOn ? "true" : "false") +
                ",\"start\":\"" + hhmm(startMin) + "\"" +
                ",\"end\":\"" + hhmm(endMin) + "\"" +
                ",\"time\":" + (minutes < 0 ? String("null") : "\"" + hhmm(minutes) + "\"") +
                ",\"window\":\"" + name(scheduleWindow(minutes)) + "\"}";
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
  uint16_t start, end;
  if (!parseHhmm(server.arg("start"), start) || !parseHhmm(server.arg("end"), end) || start == end) {
    server.send(400, "text/plain", "Schedule needs two different times, HH:MM");
    return;
  }
  onAtC = on;
  offAtC = off;
  automation = server.hasArg("automation");  // unchecked boxes are not submitted
  scheduleOn = server.hasArg("schedule");
  startMin = start;
  endMin = end;
  prefs.putFloat("on", onAtC);
  prefs.putFloat("off", offAtC);
  prefs.putBool("auto", automation);
  prefs.putBool("sched", scheduleOn);
  prefs.putUShort("start", startMin);
  prefs.putUShort("end", endMin);
  Serial.printf("settings: on %.1f C, off %.1f C, automation %d, schedule %d %s-%s\n", onAtC,
                offAtC, automation, scheduleOn, hhmm(startMin).c_str(), hhmm(endMin).c_str());
  server.send(204);
}

void handleAc() {
  String state = server.arg("state");
  if (state == "auto") {
    manual = Ac::Unknown;
    Serial.println("manual override cleared");
    server.send(204);
    return;
  }
  if (state != "on" && state != "off") {
    server.send(400, "text/plain", "state must be on, off or auto");
    return;
  }
  uint32_t now = millis();
  if (state == "on" && restingSecondsLeft(now)) {
    server.send(409, "text/plain",
                "Compressor rest: " + String(restingSecondsLeft(now)) + " s left");
    return;
  }
  manual = state == "on" ? Ac::On : Ac::Off;
  manualSince = now;
  wanted = manual;
  sendWanted();
  Serial.printf("manual override: %s\n", name(manual));
  server.send(204);
}

void handleIr() {
  String action = server.arg("action");
  if (action == "learn") {
    learning = Ac::On;
    learnSince = millis();
    Serial.println("ir learn: waiting for ON, then OFF");
  } else if (action == "test_on" || action == "test_off") {
    Ac s = action == "test_on" ? Ac::On : Ac::Off;
    if (!sendIr(s)) {
      server.send(409, "text/plain", String("'") + name(s) + "' is not learned yet");
      return;
    }
    Serial.printf("ir test: sent '%s' via LED\n", name(s));
  } else if (action == "glow") {
    // 5 s of continuous 38 kHz carrier: easy to spot with a phone camera,
    // unlike a ~0.1 s remote frame. Duty-cycled, so safe for an unresistored LED.
    irrecv.disableIRIn();
    for (int i = 0; i < 100; ++i) irsend.mark(50000);
    irsend.space(0);
    irrecv.enableIRIn();
    Serial.println("ir test: 5 s glow");
  } else if (action == "use_flipper" || action == "use_ir") {
    transmitter = action == "use_ir" ? Transmitter::IrLed : Transmitter::Flipper;
    prefs.putBool("tx_ir", transmitter == Transmitter::IrLed);
    confirmed = Ac::Unknown;  // the new path has not sent anything yet
    Serial.printf("transmitter: %s\n", name(transmitter));
  } else {
    server.send(400, "text/plain", "unknown action");
    return;
  }
  server.send(204);
}

// Firmware update over HTTP (pio run -e ota -t upload). Plain HTTP from the
// uploader to the ESP32, so it works across subnets and through the Mac's
// firewall, unlike espota which needs the ESP32 to connect back.
void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    Serial.printf("update: receiving %s\n", upload.filename.c_str());
    Update.begin(UPDATE_SIZE_UNKNOWN);
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    Update.write(upload.buf, upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    Update.end(true);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
  }
}

void handleUpdateDone() {
  if (Update.hasError()) {
    server.send(500, "text/plain", String("update failed: ") + Update.errorString());
    return;
  }
  server.send(200, "text/plain", "update ok, rebooting\n");
  delay(200);
  ESP.restart();
}

void serviceWifi() {
  wifiManager.process();
  if (WiFi.status() != WL_CONNECTED) return;
  if (!serverStarted) {
    server.on("/", [] { server.send_P(200, "text/html; charset=utf-8", kPage); });
    server.on("/status", handleStatus);
    server.on("/settings", HTTP_POST, handleSettings);
    server.on("/ac", HTTP_POST, handleAc);
    server.on("/ir", HTTP_POST, handleIr);
    server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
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
  irsend.begin();
  // The LED module has no transistor, so the GPIO itself powers the LED: use the
  // strongest drive (~40 mA instead of the default ~20 mA) for more range.
  gpio_set_drive_capability(static_cast<gpio_num_t>(kIrTxPin), GPIO_DRIVE_CAP_3);
  irrecv.enableIRIn();

  prefs.begin("cooler");
  onAtC = prefs.getFloat("on", kDefaultOnAtC);
  offAtC = prefs.getFloat("off", kDefaultOffAtC);
  automation = prefs.getBool("auto", true);
  scheduleOn = prefs.getBool("sched", scheduleOn);
  startMin = prefs.getUShort("start", startMin);
  endMin = prefs.getUShort("end", endMin);
  transmitter = prefs.getBool("tx_ir", false) ? Transmitter::IrLed : Transmitter::Flipper;
  loadSignal(Ac::On);
  loadSignal(Ac::Off);
  Serial.printf("thermostat: on at %.1f C, off at %.1f C\n", onAtC, offAtC);
  configTzTime(kTimezone, "pool.ntp.org", "time.google.com");  // syncs once Wi-Fi is up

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
  readIr();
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
  // The room cooling past the off threshold means the AC is running, even when
  // it was switched on by its own remote, so "off" is sent on that edge even if
  // the last command we sent was already "off".
  bool cooledDown = !isnan(roomTemp) && roomTemp > offAtC && temp <= offAtC;
  roomTemp = temp;

  if (manual != Ac::Unknown && now - manualSince >= kManualMs) {
    manual = Ac::Unknown;
    Serial.println("manual override expired");
  }
  if (manual == Ac::On && temp <= offAtC) {
    manual = Ac::Unknown;  // a manual "on" ends once the room is cool; auto-off takes over
  }
  // Priority: manual override, automation switch, then the thermostat:
  // auto-off at the low threshold around the clock, auto-on only inside the schedule.
  bool autoOnAllowed = scheduleWindow(localMinutes()) == Window::In;
  Ac target = manual != Ac::Unknown               ? manual
              : !automation                       ? wanted
              : temp <= offAtC                    ? Ac::Off
              : temp >= onAtC && autoOnAllowed    ? Ac::On
                                                  : wanted;
  if (target == Ac::On && restingSecondsLeft(now)) {
    Serial.printf("T %.1f, compressor resting %lus more\n", temp, restingSecondsLeft(now));
    return;
  }
  if (target != wanted || (target == Ac::Off && cooledDown && manual == Ac::Unknown)) {
    wanted = target;
    sendWanted();
  }
  Serial.printf("T %.1f, AC wanted %s, confirmed %s\n", temp, name(wanted), name(confirmed));
}

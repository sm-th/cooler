// Room thermostat. Reads a DHT11 and switches the AC by replaying its remote's
// "on"/"off" IR signal, through one of two transmitters (chosen on the web page):
//  - Flipper Zero running flipper/ac_relay.js, over UART; it answers "ok on" /
//    "ok off" after transmitting and unacknowledged commands are retried;
//  - an IR LED module on the ESP32, with signals learned from the remote through
//    an IR receiver module (no acknowledgement: IR is one-way).
//
// Wi-Fi: joins the last saved network. When it can't (a new place, or the router
// is down at boot) it opens the access point "cooler-setup": join it from a phone
// and pick the network; the saved one keeps being retried meanwhile. Once online
// the IP is posted to Telegram; http://<ip>/ shows the status and lets you change
// the thresholds, the automation switch, the night schedule and the device setup
// (Telegram bot, passwords, time zone), all stored on the device.
//
// Firmware updates come over the internet from signed releases (see ota.h).
#include <Arduino.h>
#include <DHT.h>
#include <ESPmDNS.h>
#include <IRrecv.h>
#include <IRremoteESP8266.h>
#include <IRsend.h>
#include <IRutils.h>
#include <Preferences.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFiManager.h>

#include <algorithm>

#include "ota.h"
#include "telegram.h"
#include "weather.h"

constexpr uint32_t kNetworkTaskStack = 20 * 1024;  // TLS for Telegram, web server, Wi-Fi portal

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
constexpr uint32_t kWifiRetryMs = 60 * 1000;   // retry the saved network while the portal is up
constexpr size_t kWindow = 5;                  // median filter against DHT11 glitches
constexpr uint32_t kManualMs = 30 * 60 * 1000; // a web on/off overrides the thermostat this long
constexpr const char* kHostname = "cooler";
constexpr const char* kSetupAp = "cooler-setup";
constexpr const char* kDefaultTimezone = "UTC0";  // POSIX TZ; set yours on the web page
constexpr const char* kWebUser = "admin";           // user name for the optional web password

enum class Ac { Unknown, On, Off };
enum class Transmitter { Flipper, IrLed };

DHT dht(kDhtPin, DHT11);
Preferences prefs;
WiFiManager wifiManager;
WebServer server(80);
bool serverStarted = false;
uint32_t lastAnnounceAt = 0;
uint32_t lastWifiRetryAt = 0;
bool announcedOnline = false;  // "Online: http://<ip>/" goes to Telegram once per boot
String timeZone = kDefaultTimezone;  // POSIX TZ string
String webPassword;    // empty: the web page is open to the local network
String setupApPassword;  // empty: "cooler-setup" is an open network
String weatherLocation;  // "lat,lon" for the outdoor weather, or empty
String telegramToken;      // stored on the device, never sent back by the web page
String telegramChats;      // only digits, '-' and ','
bool telegramReachable = false;  // getMe worked with the current token
IRsend irsend(kIrTxPin);
IRrecv irrecv(kIrRxPin, kIrCaptureSize, kIrFrameGapMs, true);
decode_results irResult;
std::vector<uint16_t> irSignal[2];  // [0] = on, [1] = off; raw mark/space timings in µs
Ac learning = Ac::Unknown;           // which signal the next capture is stored as
// IR leaves only from the thermostat task (core 1). The carrier is timed in software,
// and Wi-Fi interrupts on core 0 stretch it until the AC ignores the frame. The
// network side (web page, Telegram) asks for a send through these two.
bool sendRequested = false;          // send `wanted` on the next thermostat pass
Ac testRequested = Ac::Unknown;      // send this learned signal once, as a test
String lastChange = "none yet";      // last on/off command: what, when, by whom
String telegramLast;  // last Telegram update handled, for /status (network task)
void telegramNotify(const String& text);

// Two tasks share the thermostat state: loop() runs the thermostat and nothing
// else, networkTask() runs Wi-Fi, the web page, Telegram and updates, so a slow
// network can never hold up switching the AC. State both touch is guarded by
// stateMutex, and the network task never does network I/O while holding it.
SemaphoreHandle_t stateMutex;
struct StateLock {
  StateLock() { xSemaphoreTakeRecursive(stateMutex, portMAX_DELAY); }
  ~StateLock() { xSemaphoreGiveRecursive(stateMutex); }
};
std::vector<String> outbox;  // Telegram messages raised by the thermostat, sent by the network task
constexpr size_t kOutboxMax = 20;
volatile uint32_t lastThermostatPassAt = 0;  // health check: how long since loop() last ran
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
    telegramNotify(String("⌛ Learning timed out: no ") + (learning == Ac::On ? "ON" : "OFF") +
                   " signal. Is the receiver connected to D19?");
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
  telegramNotify(learning == Ac::On
                     ? "✅ ON recorded (" + String(length) + " timings). 👉 Now press OFF on the remote."
                     : "✅ OFF recorded (" + String(length) + " timings). 🎉 The new remote is learned.");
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
<div class="m" id="outside"></div>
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
<h3>Setup</h3>
<p class="m">Firmware <b id="ver">—</b>. Secrets are stored on the device and never shown; leave a field blank to keep it, enter "-" to clear it.</p>
<form id="s">
<label>Telegram bot token <span class="m" id="tgset"></span></label><input name="tg_token" type="password" autocomplete="off">
<label>Telegram chat ids allowed to control (comma-separated)</label><input name="tg_chats" id="tgchats">
<label>Password for the "cooler-setup" Wi-Fi, 8+ characters <span class="m" id="apset"></span></label><input name="ap_pass" type="password" autocomplete="off">
<label>Password for this page, user "admin" <span class="m" id="webset"></span></label><input name="web_pass" type="password" autocomplete="off">
<label>Time zone (POSIX TZ, e.g. UTC0 or CET-1CEST,M3.5.0,M10.5.0/3)</label><input name="tz" id="tz">
<label>Location for outdoor weather, "latitude,longitude" (optional)</label><input name="loc" id="loc" placeholder="51.5072,-0.1276">
<button>Save setup</button>
</form>
<script>
const ac={on:"on",off:"off",unknown:"unknown"};
let loaded=false;
async function poll(){
  try{
    const s=await (await fetch("/status")).json();
    temp.textContent=s.temp==null?"—":s.temp.toFixed(1)+" °C";
    hum.textContent=s.humidity==null?"—":s.humidity.toFixed(0);
    outside.textContent=s.outside?"outside "+s.outside:"";
    let a=ac[s.confirmed];
    if(s.wanted!==s.confirmed) a+=" → "+ac[s.wanted]+" (sending)";
    document.getElementById("ac").textContent=a;
    rest.textContent=s.resting_s?"compressor rest "+s.resting_s+" s":"";
    mode.textContent=s.mode;
    clock.textContent=s.time==null?"clock not synced":"time "+s.time;
    tx.textContent=s.transmitter==="ir"?"IR LED":"Flipper";
    lon.textContent=s.ir_on?s.ir_on+" timings":"not learned";
    loff.textContent=s.ir_off?s.ir_off+" timings":"not learned";
    seen.textContent=s.ir_seen;
    learning.textContent=s.learning==="unknown"?"":"— press "+s.learning.toUpperCase()+" on the AC remote now";
    ver.textContent="v"+s.version+" · "+s.update;
    if(!loaded){
      on.value=s.on;off.value=s.off;automation.checked=s.automation;
      schedule.checked=s.schedule;start.value=s.start;end.value=s.end;
      tgchats.value=s.tg_chats;tz.value=s.tz;loc.value=s.location;loaded=true;
    }
    const set=b=>b?"(set)":"(not set)";
    tgset.textContent=set(s.tg_token_set);apset.textContent=set(s.ap_pass_set);webset.textContent=set(s.web_pass_set);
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
document.getElementById("s").onsubmit=e=>{e.preventDefault();send("/setup",new FormData(e.target),"Setup saved");e.target.reset();loaded=false;};
poll();setInterval(poll,3000);
</script></body></html>)html";

String jsonNumber(float v) {
  return isnan(v) ? String("null") : String(v, 1);
}

// ---- shared by the web page and the Telegram bot ----

String modeText(int minutes) {
  uint32_t manualS = manualSecondsLeft(millis());
  if (manualS) return "manual for " + String((manualS + 59) / 60) + " more min, then auto";
  if (!automation) return "automation off";
  Window w = scheduleWindow(minutes);
  if (w == Window::Out) return "auto-off only; auto-on from " + hhmm(startMin);
  if (w == Window::Unknown) return "auto-off only until the clock syncs";
  return "auto-on and auto-off";
}

const char* acLine(Ac s) {
  return s == Ac::On ? "❄️ AC on" : s == Ac::Off ? "💤 AC off" : "❔ AC state unknown";
}

// Telegram status message. Network task only (it reads the weather).
String statusText() {
  int minutes = localMinutes();
  uint32_t restS = restingSecondsLeft(millis());
  String s = isnan(roomTemp) ? String("🏠 Room: no reading yet")
                             : "🏠 Room " + String(roomTemp, 1) + " °C, " +
                                   String(roomHumidity, 0) + "%";
  String outside = weather::text();
  if (outside.length()) s += "\n🌍 Outside: " + outside;
  s += String("\n") + acLine(confirmed);
  if (wanted != confirmed) s += String(" → sending ") + name(wanted);
  s += "\n🤖 " + modeText(minutes);
  s += "\n🎯 On at " + String(onAtC, 1) + " °C · off at " + String(offAtC, 1) + " °C";
  s += "\n🌙 Schedule " + (scheduleOn ? hhmm(startMin) + "–" + hhmm(endMin) : String("off"));
  s += "\n🕒 " + (minutes < 0 ? String("clock not synced") : hhmm(minutes));
  if (restS) s += "\n⏳ Compressor rest " + String(restS) + " s";
  s += "\n🔁 Last change: " + lastChange;
  s += "\n📦 v" + ota::version();
  return s;
}

// Validators return an empty string when the value is acceptable.
String checkThresholds(float on, float off) {
  if (off >= kMinThresholdC && on <= kMaxThresholdC && on - off >= kMinGapC) return "";
  return String("Need ") + String(kMinThresholdC, 0) + " ≤ off, on ≤ " +
         String(kMaxThresholdC, 0) + ", on − off ≥ " + String(kMinGapC, 1) + " °C";
}

void saveThresholds(float on, float off) {
  onAtC = on;
  offAtC = off;
  prefs.putFloat("on", onAtC);
  prefs.putFloat("off", offAtC);
  Serial.printf("thresholds: on %.1f C, off %.1f C\n", onAtC, offAtC);
}

void saveSchedule(bool enabled, uint16_t start, uint16_t end) {
  scheduleOn = enabled;
  startMin = start;
  endMin = end;
  prefs.putBool("sched", scheduleOn);
  prefs.putUShort("start", startMin);
  prefs.putUShort("end", endMin);
  Serial.printf("schedule %d %s-%s\n", scheduleOn, hhmm(startMin).c_str(), hhmm(endMin).c_str());
}

void saveAutomation(bool enabled) {
  automation = enabled;
  prefs.putBool("auto", automation);
  Serial.printf("automation %d\n", automation);
}

// Records an on/off command for the status and tells the Telegram chats.
void announce(Ac s, const String& source) {
  int minutes = localMinutes();
  lastChange = String(name(s)) + (minutes < 0 ? "" : " at " + hhmm(minutes)) + ", " + source;
  telegramNotify(String(s == Ac::On ? "❄️ AC on" : "💤 AC off") + " · " + source);
}

void startLearning() {
  learning = Ac::On;
  learnSince = millis();
  Serial.println("ir learn: waiting for ON, then OFF");
  telegramNotify("📡 Learning the remote: point it at the receiver and press ON.");
}

// state: "on", "off" (manual for kManualMs) or "auto"; source says who asked.
// Returns an error or "".
String applyManual(const String& state, const String& source) {
  if (state == "auto") {
    manual = Ac::Unknown;
    Serial.println("manual override cleared");
    return "";
  }
  if (state != "on" && state != "off") return "state must be on, off or auto";
  uint32_t now = millis();
  if (state == "on" && restingSecondsLeft(now)) {
    return "Compressor rest: " + String(restingSecondsLeft(now)) + " s left";
  }
  manual = state == "on" ? Ac::On : Ac::Off;
  manualSince = now;
  wanted = manual;
  sendRequested = true;
  Serial.printf("manual override: %s\n", name(manual));
  announce(manual, source);
  return "";
}

// With a web password set, every page and endpoint needs it (user "admin"):
// hotel and office networks are shared with strangers.
bool authorized() {
  if (!webPassword.length() || server.authenticate(kWebUser, webPassword.c_str())) return true;
  server.requestAuthentication();
  return false;
}

void handleStatus() {
  if (!authorized()) return;
  StateLock lock;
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
                ",\"window\":\"" + name(scheduleWindow(minutes)) + "\"" +
                ",\"mode\":\"" + modeText(minutes) + "\"" +
                ",\"version\":\"" + ota::version() + "\"" +
                ",\"update\":\"" + ota::lastCheck() + "\"" +
                ",\"uptime_s\":" + String(millis() / 1000) + ",\"telegram_last\":\"" + telegramLast +
                "\",\"telegram_error\":\"" + telegram::lastError() +
                "\",\"heap\":" + String(ESP.getFreeHeap()) +
                ",\"thermostat_ms\":" + String(millis() - lastThermostatPassAt) +
                ",\"max_block\":" + String(ESP.getMaxAllocHeap()) +
                ",\"tg_token_set\":" + (telegramToken.length() ? "true" : "false") +
                ",\"tg_chats\":\"" + telegramChats + "\"" +
                ",\"ap_pass_set\":" + (setupApPassword.length() ? "true" : "false") +
                ",\"web_pass_set\":" + (webPassword.length() ? "true" : "false") +
                ",\"location\":\"" + weatherLocation + "\"" + weather::json() +
                ",\"tz\":\"" + timeZone + "\"}";
  server.send(200, "application/json", json);
}

void handleSettings() {
  if (!authorized()) return;
  StateLock lock;
  float on = server.arg("on").toFloat();
  float off = server.arg("off").toFloat();
  String error = checkThresholds(on, off);
  if (error.length()) {
    server.send(400, "text/plain; charset=utf-8", error);
    return;
  }
  uint16_t start, end;
  if (!parseHhmm(server.arg("start"), start) || !parseHhmm(server.arg("end"), end) || start == end) {
    server.send(400, "text/plain", "Schedule needs two different times, HH:MM");
    return;
  }
  saveThresholds(on, off);
  saveAutomation(server.hasArg("automation"));  // unchecked boxes are not submitted
  saveSchedule(server.hasArg("schedule"), start, end);
  server.send(204);
}

void handleAc() {
  if (!authorized()) return;
  StateLock lock;
  String error = applyManual(server.arg("state"), "web page");
  if (error.length()) {
    server.send(409, "text/plain", error);
    return;
  }
  server.send(204);
}

void handleIr() {
  if (!authorized()) return;
  StateLock lock;
  String action = server.arg("action");
  if (action == "learn") {
    startLearning();
  } else if (action == "test_on" || action == "test_off") {
    Ac s = action == "test_on" ? Ac::On : Ac::Off;
    if (signalFor(s).empty()) {
      server.send(409, "text/plain", String("'") + name(s) + "' is not learned yet");
      return;
    }
    testRequested = s;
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

// ---- Telegram bot ----
// The bot token and the chats allowed to use it (comma-separated ids; group ids
// are negative) are stored on the device and entered on the web page. Without a
// token the bot is off. Other chats only get their chat id back, so it can be
// added to the allowed list.
constexpr uint32_t kTelegramPollMs = 3000;
uint32_t lastTelegramPollAt = 0;
long lastUpdateId = 0;  // the last update handled; the next poll confirms it
String deferredCommand;  // /update or /rollback, run after Telegram confirms receipt
String deferredChat;

const char kTelegramHelp[] =
    "/status – control panel with buttons\n"
    "/on, /off – switch the AC now (holds 30 min), /auto – back to automation\n"
    "/learn – learn a new remote (press ON, then OFF)\n"
    "/set 27.5 26.3 – turn on at / turn off at, °C\n"
    "/schedule 00:00 12:00 – hours when auto-on is allowed; /schedule off\n"
    "/automation on | off\n"
    "/version – firmware and update status\n"
    "/update – install the latest release now\n"
    "/rollback – return to the previous firmware";

constexpr float kButtonStepC = 0.5;

String button(const String& text, const char* data) {
  return "{\"text\":\"" + text + "\",\"callback_data\":\"" + data + "\"}";
}

// Inline keyboard under the status message; button labels show current values.
String panelKeyboard() {
  String schedule = scheduleOn ? hhmm(startMin) + "-" + hhmm(endMin) : String("off");
  return "[[" + button("❄️ On", "on") + "," + button("💤 Off", "off") + "," +
         button("🤖 Auto", "auto") + "],[" +
         button("🔽 On at " + String(onAtC - kButtonStepC, 1), "on-") + "," +
         button("🔼 On at " + String(onAtC + kButtonStepC, 1), "on+") + "],[" +
         button("🔽 Off at " + String(offAtC - kButtonStepC, 1), "off-") + "," +
         button("🔼 Off at " + String(offAtC + kButtonStepC, 1), "off+") + "],[" +
         button(String(automation ? "🟢" : "⚪️") + " Automation", "automation") + "," +
         button("🌙 " + schedule, "schedule") + "],[" +
         button("📡 Learn", "learn") + "," + button("🧪 Test ON", "test_on") + "," +
         button("🧪 Test OFF", "test_off") + "],[" + button("🔄 Refresh", "refresh") + "]]";
}

// Handles a panel button; returns the short notice Telegram pops up.
String telegramButton(const String& data, const String& who) {
  if (data == "on" || data == "off" || data == "auto") {
    String error = applyManual(data, "Telegram, " + who);
    if (error.length()) return error;
    return data == "auto" ? "Back to automation" : "Sent " + data;
  }
  if (data == "learn") {
    startLearning();
    return "Press ON on the remote, then OFF";
  }
  if (data == "test_on" || data == "test_off") {
    Ac s = data == "test_on" ? Ac::On : Ac::Off;
    if (signalFor(s).empty()) return String(name(s)) + " is not learned yet";
    testRequested = s;
    return String("Sending ") + name(s) + " via the IR LED";
  }
  if (data == "on-" || data == "on+" || data == "off-" || data == "off+") {
    float step = data.endsWith("+") ? kButtonStepC : -kButtonStepC;
    float on = onAtC + (data.startsWith("on") ? step : 0);
    float off = offAtC + (data.startsWith("off") ? step : 0);
    String error = checkThresholds(on, off);
    if (error.length()) return error;
    saveThresholds(on, off);
    return "On at " + String(onAtC, 1) + ", off at " + String(offAtC, 1);
  }
  if (data == "automation") {
    saveAutomation(!automation);
    return automation ? "Automation on" : "Automation off";
  }
  if (data == "schedule") {
    saveSchedule(!scheduleOn, startMin, endMin);
    return scheduleOn ? "Auto-on only " + hhmm(startMin) + "-" + hhmm(endMin)
                      : String("Auto-on at any time");
  }
  return "";  // refresh
}

bool telegramAllowed(const String& chatId) {
  return ("," + telegramChats + ",").indexOf("," + chatId + ",") >= 0;
}

// Sends `text` to every allowed chat, with an inline keyboard when given.
// Network task only. Messages raised while an update downloads are dropped: a
// second TLS session next to the download doesn't fit in memory.
void telegramSend(const String& text, const String& keyboard) {
  if (!telegramToken.length() || WiFi.status() != WL_CONNECTED || ota::busy()) {
    Serial.printf("telegram (not sent): %s\n", text.c_str());
    return;
  }
  for (int start = 0; start < (int)telegramChats.length();) {
    int comma = telegramChats.indexOf(',', start);
    if (comma < 0) comma = telegramChats.length();
    String chat = telegramChats.substring(start, comma);
    telegram::send(chat, text, keyboard);
    start = comma + 1;
  }
}

// Thermostat side: queue the message for the network task.
void telegramNotify(const String& text) {
  StateLock lock;
  if (outbox.size() < kOutboxMax) outbox.push_back(text);
}

void flushOutbox() {
  if (!telegramToken.length() || !telegramReachable || ota::busy()) return;
  std::vector<String> pending;
  {
    StateLock lock;
    pending.swap(outbox);
  }
  for (const String& text : pending) telegramSend(text, "");
}

// Network task: the update module's messages go out directly.
void telegramPost(const String& text) { telegramSend(text, ""); }

// A new release: one tap installs it.
void telegramOfferUpdate(const String& text) {
  telegramSend(text, "[[" + button("⬇️ Install update", "update") + "]]");
}

String telegramCommand(const String& cmd, const String& args, const String& who) {
  if (cmd == "/version") return ota::statusText();
  if (cmd == "/learn") {
    startLearning();
    return "";  // startLearning already posted the instructions
  }
  if (cmd == "/on" || cmd == "/off" || cmd == "/auto") {
    String error = applyManual(cmd.substring(1), "Telegram, " + who);
    if (error.length()) return error;
    return (cmd == "/auto" ? String("Back to automation.") : "Sent " + cmd.substring(1) + ".") +
           "\n\n" + statusText();
  }
  if (cmd == "/set") {
    float on, off;
    if (sscanf(args.c_str(), "%f %f", &on, &off) != 2) return "Usage: /set 27.5 26.3";
    String error = checkThresholds(on, off);
    if (error.length()) return error;
    saveThresholds(on, off);
    return "On at " + String(onAtC, 1) + " °C, off at " + String(offAtC, 1) + " °C.";
  }
  if (cmd == "/schedule") {
    if (args == "off") {
      saveSchedule(false, startMin, endMin);
      return "Schedule off: auto-on allowed at any time.";
    }
    uint16_t start, end;
    int space = args.indexOf(' ');
    if (space < 0 || !parseHhmm(args.substring(0, space), start) ||
        !parseHhmm(args.substring(space + 1), end) || start == end) {
      return "Usage: /schedule 00:00 12:00 or /schedule off";
    }
    saveSchedule(true, start, end);
    return "Auto-on allowed " + hhmm(startMin) + "–" + hhmm(endMin) + "; auto-off works all day.";
  }
  if (cmd == "/automation") {
    if (args != "on" && args != "off") return "Usage: /automation on | off";
    saveAutomation(args == "on");
    return automation ? "Automation on." : "Automation off: the AC is left alone.";
  }
  return kTelegramHelp;
}

void pollTelegram() {
  uint32_t now = millis();
  if (!telegramToken.length() || WiFi.status() != WL_CONNECTED || ota::busy() ||
      now - lastTelegramPollAt < kTelegramPollMs) {
    return;
  }
  lastTelegramPollAt = now;
  if (!telegramReachable && !(telegramReachable = telegram::getMe())) return;
  // Asking for the update after the last one also confirms the last one, so a
  // command that reboots the device is not delivered again after the reboot.
  telegram::Update msg;
  int got = telegram::next(lastUpdateId, msg);
  if (deferredCommand.length()) {
    String reply = deferredCommand == "/update" ? ota::checkNow(true) : ota::rollback();
    deferredCommand = "";
    if (reply.length()) telegram::send(deferredChat, reply);
    if (ota::busy()) {
      // Free Telegram's TLS session for the download; polling resumes afterwards
      // and the update just fetched is delivered again then.
      telegram::stop();
      return;
    }
  }
  if (got != 1) return;
  lastUpdateId = msg.id;
  telegramLast = String(msg.id) + (msg.button ? " button " + msg.text : String(" message"));
  if (msg.tooLong) {
    Serial.printf("telegram: update %ld too long to read, skipped\n", msg.id);
    return;
  }
  if (!msg.chatId.length()) return;  // not a message or a button press
  if (!telegramAllowed(msg.chatId)) {
    telegram::send(msg.chatId, "🔒 This chat can't control the AC. Chat id: " + msg.chatId);
    return;
  }
  if (msg.button && msg.text == "update") {  // "Install update" under an announcement
    Serial.printf("telegram %s: button update\n", msg.chatId.c_str());
    telegram::answer(msg.queryId, "⬇️ Installing...");
    deferredCommand = "/update";
    deferredChat = msg.chatId;
    telegram::send(msg.chatId, "🔎 Checking for updates...");
    return;
  }
  if (msg.button) {  // a panel button: update that message in place
    Serial.printf("telegram %s: button %s\n", msg.chatId.c_str(), msg.text.c_str());
    String toast, text, keyboard;
    {
      StateLock lock;
      toast = telegramButton(msg.text, msg.from);
      text = statusText();
      keyboard = panelKeyboard();
    }
    telegram::answer(msg.queryId, toast);
    telegram::send(msg.chatId, text, keyboard, msg.messageId);
    return;
  }
  String text = msg.text;
  text.trim();
  if (!text.startsWith("/")) return;
  int space = text.indexOf(' ');
  String cmd = space < 0 ? text : text.substring(0, space);
  String args = space < 0 ? "" : text.substring(space + 1);
  args.trim();
  int at = cmd.indexOf('@');  // groups send "/status@BotName"
  if (at >= 0) cmd = cmd.substring(0, at);
  cmd.toLowerCase();
  Serial.printf("telegram %s: %s %s\n", msg.chatId.c_str(), cmd.c_str(), args.c_str());
  if (cmd == "/update" || cmd == "/rollback") {
    deferredCommand = cmd;
    deferredChat = msg.chatId;
    telegram::send(msg.chatId, cmd == "/update" ? "🔎 Checking for updates..." : "↩️ Rolling back...");
  } else if (cmd == "/status" || cmd == "/start") {
    String status, keyboard;
    {
      StateLock lock;
      status = statusText();
      keyboard = panelKeyboard();
    }
    telegram::send(msg.chatId, status, keyboard);
  } else {
    String reply;
    {
      StateLock lock;
      reply = telegramCommand(cmd, args, msg.from);
    }
    if (reply.length()) telegram::send(msg.chatId, reply);
  }
}

// Firmware upload over the local network (pio run -e ota -t upload). Plain HTTP
// from the uploader, so it works across subnets and through the Mac's firewall.
// Needs the web password when one is set; the image still has to pass the
// self-test like any update.
bool uploadAllowed = false;

void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    uploadAllowed = !webPassword.length() || server.authenticate(kWebUser, webPassword.c_str());
    if (!uploadAllowed) return;
    Serial.printf("update: receiving %s\n", upload.filename.c_str());
    Update.begin(UPDATE_SIZE_UNKNOWN);
  } else if (!uploadAllowed) {
    return;
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    Update.write(upload.buf, upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    Update.end(true);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
  }
}

void handleUpdateDone() {
  if (!uploadAllowed) {
    server.requestAuthentication();
    return;
  }
  if (Update.hasError()) {
    server.send(500, "text/plain", String("update failed: ") + Update.errorString());
    return;
  }
  server.send(200, "text/plain", "update ok, rebooting\n");
  delay(200);
  ESP.restart();
}

// Device setup: Telegram bot, passwords, time zone. A blank secret field keeps
// the stored value and "-" clears it; secrets are never sent back to the browser.
void handleSetup() {
  if (!authorized()) return;
  StateLock lock;
  String token = server.arg("tg_token");
  String chats = server.arg("tg_chats");
  String apPass = server.arg("ap_pass");
  String webPass = server.arg("web_pass");
  String tz = server.arg("tz");
  String loc = server.arg("loc");
  loc.replace(" ", "");
  float lat, lon;
  if (loc.length() && !weather::parseLocation(loc, lat, lon)) {
    server.send(400, "text/plain", "Location: latitude,longitude in degrees, e.g. 51.5072,-0.1276");
    return;
  }
  token.trim();
  chats.replace(" ", "");
  tz.trim();
  if (!tz.length()) tz = kDefaultTimezone;
  for (char c : chats) {
    if (!isDigit(c) && c != '-' && c != ',') {
      server.send(400, "text/plain", "Chat ids: numbers separated by commas");
      return;
    }
  }
  for (char c : tz) {
    if (!isAlphaNumeric(c) && !strchr("<>+-:,./", c)) {
      server.send(400, "text/plain", "Time zone: a POSIX TZ string such as UTC0 or CET-1CEST,M3.5.0,M10.5.0/3");
      return;
    }
  }
  if (apPass.length() && apPass != "-" && apPass.length() < 8) {
    server.send(400, "text/plain", "The setup Wi-Fi password needs at least 8 characters");
    return;
  }
  if (token.length()) {
    telegramToken = token == "-" ? "" : token;
    prefs.putString("tg_token", telegramToken);
    telegram::setToken(telegramToken);
    telegramReachable = false;
  }
  telegramChats = chats;
  prefs.putString("tg_chats", telegramChats);
  if (apPass.length()) {
    setupApPassword = apPass == "-" ? "" : apPass;
    prefs.putString("ap_pass", setupApPassword);
  }
  if (webPass.length()) {
    webPassword = webPass == "-" ? "" : webPass;
    prefs.putString("web_pass", webPassword);
  }
  weatherLocation = loc;
  prefs.putString("loc", weatherLocation);
  weather::setLocation(weatherLocation);
  timeZone = tz;
  prefs.putString("tz", timeZone);
  setenv("TZ", timeZone.c_str(), 1);
  tzset();
  Serial.println("setup saved");
  server.send(204);
}

void serviceWifi() {
  wifiManager.process();
  uint32_t now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiManager.getConfigPortalActive() && wifiManager.getWiFiIsSaved() &&
        now - lastWifiRetryAt >= kWifiRetryMs) {
      lastWifiRetryAt = now;
      WiFi.begin();  // the saved network, in case it came back
    }
    return;
  }
  if (wifiManager.getConfigPortalActive()) wifiManager.stopConfigPortal();
  if (!serverStarted) {
    server.on("/", [] {
      if (authorized()) server.send_P(200, "text/html; charset=utf-8", kPage);
    });
    server.on("/status", handleStatus);
    server.on("/settings", HTTP_POST, handleSettings);
    server.on("/ac", HTTP_POST, handleAc);
    server.on("/ir", HTTP_POST, handleIr);
    server.on("/setup", HTTP_POST, handleSetup);
    server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
    server.begin();
    MDNS.begin(kHostname);
    MDNS.addService("http", "tcp", 80);
    serverStarted = true;
  }
  server.handleClient();
  if (!announcedOnline) {
    telegramNotify("🟢 Online: http://" + WiFi.localIP().toString() + "/ · Wi-Fi " + WiFi.SSID());
    announcedOnline = true;
  }
  if (lastAnnounceAt == 0 || now - lastAnnounceAt >= kAnnounceMs) {
    String ip = WiFi.localIP().toString();
    Serial.printf("web: http://%s/ or http://%s.local/\n", ip.c_str(), kHostname);
    Serial2.printf("ip %s\n", ip.c_str());  // shown on the Flipper screen
    lastAnnounceAt = now;
  }
}

void networkTask(void*);

void setup() {
  Serial.begin(115200);
  stateMutex = xSemaphoreCreateRecursiveMutex();
  ota::begin(telegramPost, telegramOfferUpdate);

  prefs.begin("cooler");
  onAtC = prefs.getFloat("on", kDefaultOnAtC);
  offAtC = prefs.getFloat("off", kDefaultOffAtC);
  automation = prefs.getBool("auto", true);
  scheduleOn = prefs.getBool("sched", scheduleOn);
  startMin = prefs.getUShort("start", startMin);
  endMin = prefs.getUShort("end", endMin);
  timeZone = prefs.getString("tz", kDefaultTimezone);
  webPassword = prefs.getString("web_pass");
  setupApPassword = prefs.getString("ap_pass");
  telegramToken = prefs.getString("tg_token");
  telegramChats = prefs.getString("tg_chats");
  weatherLocation = prefs.getString("loc");
  weather::setLocation(weatherLocation);
  telegram::setToken(telegramToken);
  configTzTime(timeZone.c_str(), "pool.ntp.org", "time.google.com");  // syncs once Wi-Fi is up

  Serial2.begin(kFlipperBaud, SERIAL_8N1, kFlipperRxPin, kFlipperTxPin);
  dht.begin();
  irsend.begin();
  // The LED module has no transistor, so the GPIO itself powers the LED: use the
  // strongest drive (~40 mA instead of the default ~20 mA) for more range.
  gpio_set_drive_capability(static_cast<gpio_num_t>(kIrTxPin), GPIO_DRIVE_CAP_3);
  irrecv.enableIRIn();
  transmitter = prefs.getBool("tx_ir", false) ? Transmitter::IrLed : Transmitter::Flipper;
  loadSignal(Ac::On);
  loadSignal(Ac::Off);
  Serial.printf("cooler v%s: on at %.1f C, off at %.1f C\n", ota::version().c_str(), onAtC, offAtC);

  WiFi.setHostname(kHostname);
  wifiManager.setConfigPortalBlocking(false);  // the thermostat must keep running without Wi-Fi
  wifiManager.setTitle("Air conditioner");
  wifiManager.setConnectTimeout(15);  // don't hold up the thermostat long at boot
  if (!wifiManager.autoConnect(kSetupAp, setupApPassword.length() ? setupApPassword.c_str() : nullptr)) {
    Serial.printf("wifi: join the '%s' network to set up Wi-Fi\n", kSetupAp);
  }
  xTaskCreatePinnedToCore(networkTask, "network", kNetworkTaskStack, nullptr, 1, nullptr, 0);
}

void runThermostat();

// The thermostat: the only thing loop() does.
void loop() {
  {
    StateLock lock;
    runThermostat();
  }
  lastThermostatPassAt = millis();
  delay(5);
}

void networkTask(void*) {
  for (;;) {
    serviceWifi();
    pollTelegram();
    flushOutbox();
    ota::loop(WiFi.status() == WL_CONNECTED, !telegramToken.length() || telegramReachable);
    weather::loop(WiFi.status() == WL_CONNECTED && !ota::busy());
    delay(5);
  }
}

void runThermostat() {
  readFlipper();
  readUsb();
  readIr();
  uint32_t now = millis();
  if (sendRequested) {
    sendRequested = false;
    sendWanted();
  }
  if (testRequested != Ac::Unknown) {
    Serial.printf("ir test: sending '%s' via LED\n", name(testRequested));
    sendIr(testRequested);
    testRequested = Ac::Unknown;
  }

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
  bool automatic = manual == Ac::Unknown;
  if (target != wanted || (target == Ac::Off && cooledDown && automatic)) {
    wanted = target;
    sendWanted();
    if (automatic) {
      announce(wanted, "automation, " + String(temp, 1) + " °C (" +
                           (wanted == Ac::On ? "on at " + String(onAtC, 1)
                                             : "off at " + String(offAtC, 1)) +
                           " °C)");
    }
  }
  Serial.printf("T %.1f, AC wanted %s, confirmed %s\n", temp, name(wanted), name(confirmed));
}

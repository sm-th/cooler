#include "weather.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>

namespace weather {
namespace {

constexpr uint32_t kRefreshMs = 15 * 60 * 1000;
constexpr uint32_t kRetryMs = 60 * 1000;

bool haveLocation = false;
float latitude = 0, longitude = 0;
bool valid = false;
float tempC = NAN;
int humidity = -1;
int code = -1;
bool isDay = true;
uint32_t lastTryAt = 0;
bool tried = false;

// WMO weather codes, as used by Open-Meteo.
const char* describe(int c) {
  if (c == 0) return isDay ? "☀️ clear" : "🌙 clear";
  if (c == 1) return isDay ? "🌤 mostly clear" : "🌙 mostly clear";
  if (c == 2) return "⛅ partly cloudy";
  if (c == 3) return "☁️ overcast";
  if (c == 45 || c == 48) return "🌫 fog";
  if (c >= 51 && c <= 57) return "🌦 drizzle";
  if (c >= 61 && c <= 67) return "🌧 rain";
  if (c >= 71 && c <= 77) return "🌨 snow";
  if (c >= 80 && c <= 82) return "🌦 showers";
  if (c == 85 || c == 86) return "🌨 snow showers";
  if (c >= 95) return "⛈ thunderstorm";
  return "🌡 weather";
}

bool fetch() {
  NetworkClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(10000);
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" + String(latitude, 4) +
               "&longitude=" + String(longitude, 4) +
               "&current=temperature_2m,relative_humidity_2m,weather_code,is_day";
  if (!http.begin(client, url)) return false;
  if (http.GET() != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  StaticJsonDocument<1536> doc;
  bool parsed = !deserializeJson(doc, http.getString());
  http.end();
  if (!parsed || !doc["current"]["temperature_2m"].is<float>()) return false;
  tempC = doc["current"]["temperature_2m"];
  humidity = doc["current"]["relative_humidity_2m"] | -1;
  code = doc["current"]["weather_code"] | -1;
  isDay = (doc["current"]["is_day"] | 1) != 0;
  valid = true;
  return true;
}

}  // namespace

bool parseLocation(const String& text, float& lat, float& lon) {
  int comma = text.indexOf(',');
  if (comma < 0) return false;
  String a = text.substring(0, comma), b = text.substring(comma + 1);
  a.trim();
  b.trim();
  if (!a.length() || !b.length()) return false;
  lat = a.toFloat();
  lon = b.toFloat();
  return lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
}

void setLocation(const String& latLon) {
  haveLocation = parseLocation(latLon, latitude, longitude);
  valid = false;
  tried = false;
}

void loop(bool wifiUp) {
  if (!haveLocation || !wifiUp) return;
  uint32_t now = millis();
  if (tried && now - lastTryAt < (valid ? kRefreshMs : kRetryMs)) return;
  tried = true;
  lastTryAt = now;
  if (!fetch()) Serial.println("weather: fetch failed");
}

String text() {
  if (!valid) return "";
  String words = describe(code);  // "<emoji> <description>"
  int space = words.indexOf(' ');
  String s = words.substring(0, space) + " " + String(tempC, 1) + " °C";
  if (humidity >= 0) s += ", " + String(humidity) + "%";
  return s + ", " + words.substring(space + 1);
}

String json() {
  if (!valid) return ",\"outside_temp\":null,\"outside\":\"\"";
  return ",\"outside_temp\":" + String(tempC, 1) + ",\"outside\":\"" + text() + "\"";
}

}  // namespace weather

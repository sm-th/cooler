// Outdoor weather for the status messages, from Open-Meteo (free, no API key).
// Network task only: fetching does TLS, and nothing on the thermostat side reads it.
#pragma once
#include <Arduino.h>

namespace weather {

// "51.5072,-0.1276" -> true. An empty string means "no location".
bool parseLocation(const String& text, float& lat, float& lon);

// Sets (or clears, with "") the location and forgets the last reading.
void setLocation(const String& latLon);

// Fetches the current weather every 15 minutes while Wi-Fi is up.
void loop(bool wifiUp);

// "🌤 31.2 °C, 64%, mostly clear", or "" without a location or a reading yet.
String text();

// JSON members for /status: "outside_temp":..,"outside":"..".
String json();

}  // namespace weather

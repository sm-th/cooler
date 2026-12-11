// Over-the-internet firmware updates with rollback.
//
// The device pulls a signed manifest (OTA_MANIFEST_URL, GitHub Releases by
// default), so it works behind any NAT. A new image boots "pending verify": it
// must reach Wi-Fi, the manifest and Telegram within kSelfTestMs, otherwise the
// bootloader returns to the previous image and that version is remembered as bad.
// Three quick reboots in a row start safe mode: only networking, Telegram and
// updates run, so a broken thermostat can still be fixed remotely.
#pragma once
#include <Arduino.h>
#include <functional>

namespace ota {

using Notify = std::function<void(const String&)>;

// Call first thing in setup(). `notify` posts to Telegram; messages raised
// before Wi-Fi is up are held until loop() sees a connection.
void begin(Notify notify);

// Call every loop(). Runs the self-test, periodic manifest checks, and the
// crash-loop counter reset.
void loop(bool wifiUp, bool telegramUp);

// Checks the manifest now. `explicitRequest` (the /update command) also
// installs a version previously rolled back from. Returns a one-line result;
// on a successful install the device reboots instead of returning.
String checkNow(bool explicitRequest);

// Boots the other app slot (the previous version) and marks the running one bad.
String rollback();

bool safeMode();
String version();
String statusText();
String lastCheck();  // result of the latest manifest check, one line

}  // namespace ota

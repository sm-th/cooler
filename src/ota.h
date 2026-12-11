// Over-the-internet firmware updates with rollback. Updates never get in the
// way of the thermostat: nothing is installed without /update, the download
// runs in its own task, and the thermostat keeps running whatever happens.
//
// The device polls a signed manifest (OTA_MANIFEST_URL, GitHub Releases by
// default), so it works behind any NAT, and announces new versions on Telegram.
// /update downloads one into the idle app slot and reboots only after the
// SHA-256 and the ECDSA signature check out. The new image boots on probation:
// it must reach Wi-Fi, the update server and Telegram within 3 minutes, or the
// bootloader returns to the previous image.
#pragma once
#include <Arduino.h>
#include <functional>

namespace ota {

using Notify = std::function<void(const String&)>;

// Call first thing in setup(). `notify` posts to Telegram; messages raised
// before Wi-Fi is up are held until loop() sees a connection. `offerUpdate`
// posts the announcement of a new version, with a button that installs it.
// Both are only ever called from the loop task.
void begin(Notify notify, Notify offerUpdate);

// Call every loop(): self-test, periodic checks, finishing a background install.
void loop(bool wifiUp, bool telegramUp);

// Checks the manifest now. With `install`, starts downloading a newer version
// in the background (the device reboots into it once verified). Returns a
// one-line result.
String checkNow(bool install);

// Boots the other app slot (the previous version) and marks the running one bad.
String rollback();

String version();
bool busy();         // an update is downloading in the background
String lastCheck();  // result of the latest manifest check, one line
String statusText();

}  // namespace ota

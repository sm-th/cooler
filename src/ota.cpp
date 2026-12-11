#include "ota.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <psa/crypto.h>

#include <algorithm>
#include <atomic>

#include "ota_key.h"

#ifndef FW_VERSION
#define FW_VERSION "0.0.0-dev"
#endif
#ifndef OTA_MANIFEST_URL
#define OTA_MANIFEST_URL "https://github.com/sm-th/cooler/releases/latest/download/manifest.json"
#endif

// The Arduino core marks a freshly installed image valid at boot unless this
// returns true. We confirm it ourselves once the self-test passes.
extern "C" bool verifyRollbackLater() { return true; }

namespace ota {
namespace {

constexpr uint32_t kCheckMs = 15 * 60 * 1000;
constexpr uint32_t kSelfTestRetryMs = 30 * 1000;  // update-server retries while the self-test runs
constexpr uint32_t kSelfTestMs = 3 * 60 * 1000;
constexpr uint32_t kStableMs = 5 * 60 * 1000;  // uptime after which a boot isn't part of a crash loop
constexpr uint32_t kCrashLoopBoots = 3;
constexpr uint32_t kRtcMagic = 0xC001E1;
constexpr uint32_t kDownloadStallMs = 20 * 1000;
constexpr uint32_t kInstallTaskStack = 16 * 1024;  // a TLS session plus the download loop

// RTC_NOINIT memory survives resets and panics but not power loss.
RTC_NOINIT_ATTR uint32_t rtcMagic;
RTC_NOINIT_ATTR uint32_t rtcBoots;       // boots in a row that died within kStableMs
RTC_NOINIT_ATTR uint32_t rtcInstalling;  // kRtcMagic while an image is being downloaded

Notify notify;
Notify offerUpdate;
Preferences prefs;  // "pending": version just installed; "why": its self-test failure; "bad": rolled-back version
bool pendingVerify = false;  // this image hasn't passed its self-test yet
bool serverReached = false;  // got an HTTPS answer from the update server (any status)
bool stableMarked = false;
bool checkedOnce = false;
uint32_t lastCheckAt = 0;
String heldNotice;        // messages waiting for Wi-Fi
String lastResult = "not checked yet";
String announcedVersion;  // newest version already announced as available

struct Manifest {
  String version;
  String url;
  String sha256;
  String signature;  // base64 DER ECDSA-P256 signature over the SHA-256 of the image
  size_t size = 0;
};

// The download runs in its own task so the thermostat keeps working meanwhile.
// While installBusy is set only that task touches `installing` and
// `installError`; loop() reads them once it sees installDone.
Manifest installing;
String installError;
std::atomic<bool> installBusy{false};
std::atomic<bool> installDone{false};

void hold(const String& text) {
  Serial.printf("ota: %s\n", text.c_str());
  heldNotice += (heldNotice.length() ? "\n" : "") + text;
}

void sendNow(const String& text) {
  Serial.printf("ota: %s\n", text.c_str());
  if (notify) notify(text);
}

// "1.2.3", "v1.2.3-4-gabc-dirty" -> 1002003; anything else -> 0.
uint32_t versionNumber(String v) {
  if (v.startsWith("v")) v.remove(0, 1);
  int major, minor, patch;
  if (sscanf(v.c_str(), "%d.%d.%d", &major, &minor, &patch) != 3) return 0;
  return major * 1000000u + minor * 1000u + patch;
}

// Returns an error or "" with the response body ready to read.
String get(HTTPClient& http, NetworkClientSecure& client, const String& url) {
  client.useBuiltinCACertBundle();
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);  // GitHub redirects to its asset CDN
  http.setConnectTimeout(15000);  // a TLS handshake can take seconds while the loop is busy
  http.setTimeout(15000);
  if (!http.begin(client, url)) return "bad URL " + url;
  int code = http.GET();
  if (code > 0) serverReached = true;  // internet and TLS work, even if there's no release yet
  if (code == HTTP_CODE_OK) return "";
  String error = code > 0 ? "HTTP " + String(code) : http.errorToString(code);
  char tlsError[96];
  if (code < 0 && client.lastError(tlsError, sizeof tlsError)) error += String(" (") + tlsError + ")";
  if (code < 0) {
    error += ", free heap " + String(ESP.getFreeHeap()) + " B, largest block " +
             String(ESP.getMaxAllocHeap()) + " B";
  }
  http.end();
  return error;
}

String loadManifest(Manifest& m) {
  NetworkClientSecure client;
  HTTPClient http;
  String error = get(http, client, OTA_MANIFEST_URL);
  if (error.length()) return error;
  StaticJsonDocument<1024> doc;
  bool parsed = !deserializeJson(doc, http.getString());
  http.end();
  if (!parsed) return "manifest is not JSON";
  m.version = doc["version"] | "";
  m.url = doc["url"] | "";
  m.sha256 = doc["sha256"] | "";
  m.signature = doc["signature"] | "";
  m.size = doc["size"] | 0;
  if (!m.version.length() || !m.url.startsWith("https://") || m.sha256.length() != 64 ||
      !m.signature.length() || !m.size) {
    return "manifest is incomplete";
  }
  return "";
}

String hex(const uint8_t* bytes, size_t n) {
  String out;
  char b[3];
  for (size_t i = 0; i < n; ++i) {
    snprintf(b, sizeof b, "%02x", bytes[i]);
    out += b;
  }
  return out;
}

bool signatureValid(const uint8_t digest[32], const String& signatureB64) {
  uint8_t sig[128];
  size_t sigLen = 0;
  if (mbedtls_base64_decode(sig, sizeof sig, &sigLen,
                            reinterpret_cast<const uint8_t*>(signatureB64.c_str()),
                            signatureB64.length()) != 0) {
    return false;
  }
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool ok = mbedtls_pk_parse_public_key(&pk, reinterpret_cast<const uint8_t*>(kOtaPublicKeyPem),
                                        sizeof kOtaPublicKeyPem) == 0 &&
            mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig, sigLen) == 0;
  mbedtls_pk_free(&pk);
  return ok;
}

// Streams the image into the inactive slot, hashing as it goes; the slot only
// becomes bootable after the hash and signature check out. Returns an error or "".
String install(const Manifest& m) {
  NetworkClientSecure client;
  HTTPClient http;
  String error = get(http, client, m.url);
  if (error.length()) return error;
  if (http.getSize() != static_cast<int>(m.size)) {
    http.end();
    return "size differs from the manifest";
  }
  if (!Update.begin(m.size)) {
    http.end();
    return String("no room: ") + Update.errorString();
  }
  psa_crypto_init();  // idempotent; mbedtls 4 does all hashing through PSA
  psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT;
  psa_hash_setup(&sha, PSA_ALG_SHA_256);
  NetworkClient* stream = http.getStreamPtr();
  static uint8_t buf[2048];
  size_t done = 0;
  uint32_t lastDataAt = millis();
  while (done < m.size && millis() - lastDataAt < kDownloadStallMs) {
    int n = stream->read(buf, std::min(sizeof buf, m.size - done));
    if (n <= 0) {
      delay(5);
      continue;
    }
    psa_hash_update(&sha, buf, n);
    if (Update.write(buf, n) != static_cast<size_t>(n)) break;
    done += n;
    lastDataAt = millis();
  }
  http.end();
  uint8_t digest[32];
  size_t digestLen = 0;
  if (psa_hash_finish(&sha, digest, sizeof digest, &digestLen) != PSA_SUCCESS) {
    psa_hash_abort(&sha);
    Update.abort();
    return "hashing failed";
  }
  if (done != m.size) {
    Update.abort();
    return "download stopped at " + String(done) + " of " + String(m.size) + " bytes";
  }
  if (!hex(digest, sizeof digest).equalsIgnoreCase(m.sha256)) {
    Update.abort();
    return "sha256 mismatch";
  }
  if (!signatureValid(digest, m.signature)) {
    Update.abort();
    return "signature does not verify";
  }
  if (!Update.end()) return String("flash error: ") + Update.errorString();
  return "";
}

void installTask(void*) {
  // Give the caller a moment to answer on Telegram and close that TLS session:
  // two sessions plus the download don't fit in memory together.
  delay(5000);
  installError = install(installing);
  installDone = true;
  vTaskDelete(nullptr);
}

}  // namespace

void begin(Notify n, Notify offer) {
  offerUpdate = offer;
  notify = n;
  prefs.begin("ota");
  if (rtcMagic != kRtcMagic) {
    rtcMagic = kRtcMagic;
    rtcBoots = 0;
    rtcInstalling = 0;
  }
  if (++rtcBoots == kCrashLoopBoots) {
    hold("⚠️ Rebooted " + String(rtcBoots) + " times in a row within minutes. The thermostat keeps "
         "running; if this goes on, /rollback returns to the previous firmware.");
  }

  esp_ota_img_states_t state;
  pendingVerify = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
                  state == ESP_OTA_IMG_PENDING_VERIFY;

  String pending = prefs.getString("pending");
  if (pending.length() && pending != FW_VERSION) {
    // We installed `pending`, yet this older image is running: the bootloader rolled back.
    String why = prefs.getString("why", "crashed or hung before passing its self-test");
    prefs.putString("bad", pending);
    prefs.remove("pending");
    prefs.remove("why");
    hold("↩️ Rolled back to v" FW_VERSION ": v" + pending + " " + why + ".");
  } else if (pending.length() && !pendingVerify) {
    prefs.remove("pending");  // flashed over USB or confirmed earlier
  }
  if (rtcInstalling == kRtcMagic) {
    rtcInstalling = 0;
    hold("⚠️ The device crashed while downloading an update; nothing was installed. "
         "/update tries again.");
  }
}

void loop(bool wifiUp, bool telegramUp) {
  uint32_t now = millis();
  if (!stableMarked && now >= kStableMs) {
    rtcBoots = 0;  // this boot lasted: the next reboot doesn't count as a crash loop
    stableMarked = true;
  }

  if (pendingVerify) {
    if (wifiUp && serverReached && telegramUp) {
      esp_ota_mark_app_valid_cancel_rollback();
      pendingVerify = false;
      prefs.remove("pending");
      hold("✅ Updated to v" FW_VERSION ": self-test passed.");
      checkedOnce = false;  // the boot-time check skipped announcing; check again now
    } else if (now >= kSelfTestMs) {
      String why = !wifiUp          ? "had no Wi-Fi"
                   : !serverReached ? "couldn't reach the update server"
                                    : "couldn't reach Telegram";
      prefs.putString("why", "failed its self-test (" + why + ")");
      if (wifiUp) sendNow("❌ v" FW_VERSION " failed its self-test (" + why + "), rolling back.");
      delay(500);
      esp_ota_mark_app_invalid_rollback_and_reboot();
    }
  }

  if (installDone) {
    installDone = false;
    installBusy = false;
    rtcInstalling = 0;
    if (installError.length()) {
      lastResult = "Update to v" + installing.version + " failed: " + installError;
      sendNow("❌ " + lastResult);
    } else {
      prefs.putString("pending", installing.version);
      sendNow("📦 v" + installing.version + " verified and installed, rebooting into it.");
      delay(500);
      ESP.restart();
    }
  }

  if (wifiUp && heldNotice.length() && notify) {
    notify(heldNotice);
    heldNotice = "";
  }

  uint32_t interval = pendingVerify && !serverReached ? kSelfTestRetryMs : kCheckMs;
  if (wifiUp && !installBusy && (!checkedOnce || now - lastCheckAt >= interval)) {
    Serial.printf("ota: %s\n", checkNow(false).c_str());
  }
}

String checkNow(bool install) {
  if (installBusy) return "Already downloading v" + installing.version + ".";
  lastCheckAt = millis();
  checkedOnce = true;
  Manifest m;
  String error = loadManifest(m);
  if (error.length()) return lastResult = "Update check failed: " + error;
  uint32_t have = versionNumber(FW_VERSION);
  uint32_t offered = versionNumber(m.version);
  if (offered <= have) {
    return lastResult = "Up to date: v" FW_VERSION " (latest release v" + m.version + ")";
  }
  if (pendingVerify) {
    return lastResult = "v" + m.version + " is out; v" FW_VERSION " must pass its self-test first";
  }
  if (!install) {
    bool rolledBack = m.version == prefs.getString("bad");
    if (!rolledBack && m.version != announcedVersion) {
      announcedVersion = m.version;
      String text = "🆕 v" + m.version + " is available (running v" FW_VERSION ").";
      Serial.printf("ota: %s\n", text.c_str());
      if (offerUpdate) offerUpdate(text);
    }
    return lastResult = "v" + m.version + (rolledBack ? " was rolled back before" : " is available") +
                        "; /update installs it";
  }
  installing = m;
  installBusy = true;
  rtcInstalling = kRtcMagic;
  if (xTaskCreate(installTask, "ota-install", kInstallTaskStack, nullptr, 1, nullptr) != pdPASS) {
    installBusy = false;
    rtcInstalling = 0;
    return lastResult = "Update to v" + m.version + " failed: not enough memory to start the download";
  }
  return lastResult = "Downloading v" + m.version + " in the background; the thermostat keeps running.";
}

String rollback() {
  if (installBusy) return "An update is downloading; try again when it's done.";
  const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
  esp_app_desc_t desc;
  if (!other || esp_ota_get_partition_description(other, &desc) != ESP_OK) {
    return "There is no previous version to return to.";
  }
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(other, &state) == ESP_OK &&
      (state == ESP_OTA_IMG_INVALID || state == ESP_OTA_IMG_ABORTED)) {
    return "The previous version failed before; not switching to it.";
  }
  if (esp_ota_set_boot_partition(other) != ESP_OK) return "Could not switch to the previous version.";
  prefs.putString("bad", FW_VERSION);
  sendNow("↩️ Rolling back from v" FW_VERSION " to the previous version, rebooting.");
  delay(500);
  ESP.restart();
  return "";
}

String version() { return FW_VERSION; }

bool busy() { return installBusy; }

String lastCheck() { return lastResult; }

String statusText() {
  String s = "Firmware v" FW_VERSION " (" + String(esp_ota_get_running_partition()->label) + ")";
  if (pendingVerify) s += ", self-test running";
  if (installBusy) s += ", downloading v" + installing.version;
  return s + "\nLast update check: " + lastResult;
}

}  // namespace ota

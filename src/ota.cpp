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
constexpr uint32_t kSafeCheckMs = 5 * 60 * 1000;
constexpr uint32_t kSelfTestRetryMs = 30 * 1000;  // manifest retries while the self-test runs
constexpr uint32_t kSelfTestMs = 3 * 60 * 1000;
constexpr uint32_t kStableMs = 5 * 60 * 1000;  // uptime after which a boot isn't part of a crash loop
constexpr uint32_t kCrashLoopBoots = 3;
constexpr uint32_t kRtcMagic = 0xC001E1;
constexpr uint32_t kDownloadStallMs = 20 * 1000;

// RTC_NOINIT memory survives resets and panics but not power loss: exactly the
// lifetime a crash-loop counter needs.
RTC_NOINIT_ATTR uint32_t rtcMagic;
RTC_NOINIT_ATTR uint32_t rtcBoots;

Notify notify;
Preferences prefs;  // "pending": version just installed; "why": its self-test failure; "bad": rolled-back version
bool safe = false;
bool pendingVerify = false;  // this image hasn't passed its self-test yet
bool serverReached = false;  // got an HTTPS answer from the update server (any status)
bool stableMarked = false;
bool checkedOnce = false;
uint32_t lastCheckAt = 0;
String heldNotice;  // messages waiting for Wi-Fi
String lastResult = "not checked yet";

struct Manifest {
  String version;
  String url;
  String sha256;
  String signature;  // base64 DER ECDSA-P256 signature over the SHA-256 of the image
  size_t size = 0;
};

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

bool get(HTTPClient& http, NetworkClientSecure& client, const String& url) {
  client.useBuiltinCACertBundle();
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);  // GitHub redirects to its asset CDN
  http.setTimeout(15000);
  if (!http.begin(client, url)) {
    lastResult = "bad URL " + url;
    return false;
  }
  int code = http.GET();
  if (code > 0) serverReached = true;  // internet and TLS work, even if there's no release yet
  if (code == HTTP_CODE_OK) return true;
  lastResult = code < 0 ? http.errorToString(code) : "HTTP " + String(code);
  http.end();
  return false;
}

bool loadManifest(Manifest& m) {
  NetworkClientSecure client;
  HTTPClient http;
  if (!get(http, client, OTA_MANIFEST_URL)) return false;
  StaticJsonDocument<1024> doc;
  DeserializationError error = deserializeJson(doc, http.getString());
  http.end();
  if (error) {
    lastResult = "manifest is not JSON";
    return false;
  }
  m.version = doc["version"] | "";
  m.url = doc["url"] | "";
  m.sha256 = doc["sha256"] | "";
  m.signature = doc["signature"] | "";
  m.size = doc["size"] | 0;
  if (!m.version.length() || !m.url.startsWith("https://") || m.sha256.length() != 64 ||
      !m.signature.length() || !m.size) {
    lastResult = "manifest is incomplete";
    return false;
  }
  return true;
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
  if (!get(http, client, m.url)) return lastResult;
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
  uint8_t buf[2048];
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

}  // namespace

void begin(Notify n) {
  notify = n;
  prefs.begin("ota");
  if (rtcMagic != kRtcMagic) {
    rtcMagic = kRtcMagic;
    rtcBoots = 0;
  }
  ++rtcBoots;
  safe = rtcBoots >= kCrashLoopBoots;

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
    hold("Rolled back to v" FW_VERSION ": v" + pending + " " + why + ". It won't be installed "
         "automatically again; /update forces it.");
  } else if (pending.length() && !pendingVerify) {
    prefs.remove("pending");  // flashed over USB or confirmed earlier
  }
  if (safe) {
    hold("Safe mode after " + String(rtcBoots) + " quick reboots: only Wi-Fi, Telegram and updates "
         "run. /update installs a fix, /rollback returns to the previous version.");
  }
}

void loop(bool wifiUp, bool telegramUp) {
  uint32_t now = millis();
  if (!stableMarked && now >= kStableMs) {
    rtcBoots = 0;  // this boot lasted: the next reboot doesn't count towards safe mode
    stableMarked = true;
  }

  if (pendingVerify) {
    if (wifiUp && serverReached && telegramUp) {
      esp_ota_mark_app_valid_cancel_rollback();
      pendingVerify = false;
      prefs.remove("pending");
      hold("Updated to v" FW_VERSION ": self-test passed.");
    } else if (now >= kSelfTestMs) {
      String why = !wifiUp            ? "had no Wi-Fi"
                   : !serverReached ? "couldn't reach the update server"
                                      : "couldn't reach Telegram";
      prefs.putString("why", "failed its self-test (" + why + ")");
      if (wifiUp) sendNow("v" FW_VERSION " failed its self-test (" + why + "), rolling back.");
      delay(500);
      esp_ota_mark_app_invalid_rollback_and_reboot();
    }
  }

  if (wifiUp && heldNotice.length() && notify) {
    notify(heldNotice);
    heldNotice = "";
  }

  uint32_t interval = pendingVerify && !serverReached ? kSelfTestRetryMs
                      : safe                            ? kSafeCheckMs
                                                        : kCheckMs;
  if (wifiUp && (!checkedOnce || now - lastCheckAt >= interval)) {
    Serial.printf("ota: %s\n", checkNow(false).c_str());
  }
}

String checkNow(bool explicitRequest) {
  lastCheckAt = millis();
  checkedOnce = true;
  Manifest m;
  if (!loadManifest(m)) return "Update check failed: " + lastResult;
  uint32_t have = versionNumber(FW_VERSION);
  uint32_t offered = versionNumber(m.version);
  if (offered <= have) {
    return lastResult = "Up to date: v" FW_VERSION " (latest release v" + m.version + ")";
  }
  if (pendingVerify) {
    return lastResult = "v" + m.version + " is out; v" FW_VERSION " must pass its self-test first";
  }
  if (!explicitRequest && m.version == prefs.getString("bad")) {
    return lastResult = "v" + m.version + " was rolled back before; /update forces it";
  }
  sendNow("Downloading v" + m.version + "...");
  String error = install(m);
  if (error.length()) return lastResult = "Update to v" + m.version + " failed: " + error;
  prefs.putString("pending", m.version);
  sendNow("v" + m.version + " verified and installed, rebooting into it.");
  delay(500);
  ESP.restart();
  return "";
}

String rollback() {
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
  sendNow("Rolling back from v" FW_VERSION " to the previous version, rebooting.");
  delay(500);
  ESP.restart();
  return "";
}

bool safeMode() { return safe; }

String lastCheck() { return lastResult; }

String version() { return FW_VERSION; }

String statusText() {
  String s = "Firmware v" FW_VERSION " (" + String(esp_ota_get_running_partition()->label) + ")";
  if (pendingVerify) s += ", self-test running";
  if (safe) s += ", SAFE MODE";
  return s + "\nLast update check: " + lastResult;
}

}  // namespace ota

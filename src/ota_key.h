// Public half of the release signing key (ECDSA P-256). Releases are signed in
// CI with the private half (GitHub secret OTA_SIGNING_KEY); the device refuses
// any firmware whose signature doesn't verify against this key.
// Forks: generate your own pair (see README) and replace this key.
#pragma once

static const char kOtaPublicKeyPem[] = R"(-----BEGIN PUBLIC KEY-----
MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEhPTv4s4i+OCTCfHv5k944j763Scr
ModQL8xTf2O5eDhziAwaW+XtD9CofnwypkBbKR2zQt2IoMU+/T14wDN9Zw==
-----END PUBLIC KEY-----
)";

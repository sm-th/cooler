#!/usr/bin/env bash
# Signs a firmware image and writes the OTA manifest the device polls.
#   OTA_SIGNING_KEY="$(cat key.pem)" scripts/sign-release.sh firmware.bin v1.2.3 owner/repo > manifest.json
# The signature is ECDSA P-256 over the image's SHA-256 (DER, base64); the
# device checks it against src/ota_key.h before switching to the new image.
set -euo pipefail

image=$1 tag=$2 repo=$3
: "${OTA_SIGNING_KEY:?set OTA_SIGNING_KEY to the PEM private key}"

key=$(mktemp)
trap 'rm -f "$key"' EXIT
printf '%s\n' "$OTA_SIGNING_KEY" > "$key"

sha256=$(openssl dgst -sha256 -r "$image" | cut -d' ' -f1)
signature=$(openssl dgst -sha256 -sign "$key" "$image" | openssl base64 -A)
size=$(wc -c < "$image" | tr -d ' ')

jq -n \
  --arg version "${tag#v}" \
  --arg url "https://github.com/$repo/releases/download/$tag/firmware.bin" \
  --arg sha256 "$sha256" \
  --arg signature "$signature" \
  --argjson size "$size" \
  '{version: $version, url: $url, size: $size, sha256: $sha256, signature: $signature}'

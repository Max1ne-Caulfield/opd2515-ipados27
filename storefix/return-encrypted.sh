#!/usr/bin/env bash
# Run after build-on-mac.sh succeeds on the cloud Mac.
# Bundles build outputs, encrypts with a random one-time password, uploads only the ciphertext,
# and prints the filebin URL plus the password to send back to the assistant.
set -euo pipefail
cd "$(dirname "$0")"

for f in auth-stage.tar.gz auth-stage.tar.gz.sha256 auth-build-report.json; do
  [ -f "$f" ] || { echo "ERROR: missing $f (run build-on-mac.sh first)" >&2; exit 1; }
done
command -v openssl >/dev/null 2>&1 || { echo "ERROR: missing openssl" >&2; exit 1; }
command -v curl >/dev/null 2>&1 || { echo "ERROR: missing curl" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "ERROR: missing python3" >&2; exit 1; }

rm -f auth-return.tar.gz auth-return.tar.gz.enc
FILES=(auth-stage.tar.gz auth-stage.tar.gz.sha256 auth-build-report.json)
for f in build-compat.log build-anisetted.log build-sapd.log build-nacd.log; do
  [ -f "$f" ] && FILES+=("$f")
done
tar -czf auth-return.tar.gz "${FILES[@]}"

PASS="$(openssl rand -hex 24)"
openssl enc -aes-256-cbc -pbkdf2 -iter 100000 -md sha256 -salt \
  -in auth-return.tar.gz -out auth-return.tar.gz.enc -pass pass:"$PASS"
openssl enc -d -aes-256-cbc -pbkdf2 -iter 100000 -md sha256 \
  -in auth-return.tar.gz.enc -pass pass:"$PASS" | cmp -s - auth-return.tar.gz
echo "local encrypt/decrypt round-trip OK"

RESP="$(curl -sS --fail -X POST \
  -H 'filename: auth-return.tar.gz.enc' \
  -H 'Content-Type: application/octet-stream' \
  --data-binary @auth-return.tar.gz.enc \
  https://filebin.net/)"
BIN="$(printf '%s' "$RESP" | python3 -c 'import json,sys; print(json.load(sys.stdin)["bin"]["id"])')"
URL="https://filebin.net/$BIN/auth-return.tar.gz.enc"

shasum -a 256 auth-return.tar.gz auth-return.tar.gz.enc
printf '\n=== SEND THESE TWO LINES BACK ===\nURL=%s\nPASS=%s\n' "$URL" "$PASS"
echo "Ciphertext expires automatically (filebin default). Do not send the plaintext archive."

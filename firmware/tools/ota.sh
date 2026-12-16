#!/bin/bash
# Wi-Fi update: builds the firmware and sends it to the desk light.
#   tools/ota.sh               -> http://desklight.local
#   tools/ota.sh 192.168.1.50  -> that address
# Needs ota.ini with the same key the board was built with (see ota.ini.example).
set -euo pipefail
cd "$(dirname "$0")/.."
HOST="${1:-desklight.local}"
PIO="${PIO:-$HOME/.platformio/penv/bin/pio}"
KEY=$(sed -n 's/^[[:space:]]*key[[:space:]]*=[[:space:]]*//p' ota.ini 2>/dev/null | tr -d '[:space:]')
if [ ${#KEY} -lt 16 ]; then echo "No key in ota.ini (copy ota.ini.example and set one)"; exit 1; fi
"$PIO" run -s
BIN=.pio/build/desklight/firmware.bin
SIZE=$(stat -f%z "$BIN"); MD5=$(md5 -q "$BIN")
WANT=$(sed -n 's/^#define FW_VERSION "\(.*\)"/\1/p' src/main.cpp)
HDR=$(mktemp); trap 'rm -f "$HDR"' EXIT; chmod 600 "$HDR"
printf 'X-OTA-Key: %s\n' "$KEY" > "$HDR"   # key never shows on the command line
curl -4 -s --max-time 5 "http://$HOST/state" >/dev/null || { echo "The desk light does not answer at http://$HOST"; exit 1; }
echo "Sending v$WANT ($SIZE bytes) to $HOST ..."
curl -4 -sS --fail-with-body --max-time 300 -H @"$HDR" -H "X-OTA-MD5: $MD5" -H "X-OTA-Size: $SIZE" \
  -F "firmware=@$BIN;type=application/octet-stream" "http://$HOST/update"
echo "Waiting for it to restart ..."
sleep 6
for i in $(seq 1 30); do
  if curl -4 -s --max-time 3 "http://$HOST/state" | grep -q "\"version\":\"$WANT\""; then echo "Running v$WANT"; exit 0; fi
  sleep 2
done
echo "It did not come back with v$WANT within 60 s"; exit 1

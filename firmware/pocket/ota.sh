#!/bin/bash
# Build Decky Pocket firmware and push it over Wi-Fi.  Usage: ./ota.sh [ip]   (default decky-pocket's last IP)
set -e
cd "$(dirname "$0")"
IP="${1:-192.168.1.23}"
PW=$(sed -n 's/#define OTA_PASSWORD "\(.*\)"/\1/p' secrets.h)
ESPOTA=$(ls ~/Library/Arduino15/packages/esp8266/hardware/esp8266/*/tools/espota.py | head -1)
arduino-cli compile --fqbn esp8266:esp8266:nodemcuv2 --output-dir build . | tail -1
python3 "$ESPOTA" -i "$IP" -p 8266 -a "$PW" -f build/pocket.ino.bin
echo "Pushed to $IP"

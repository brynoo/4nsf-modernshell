#!/bin/bash
# Stores your phone's hotspot name and password in the ESP32 (over the USB cable, macOS/Linux).
#
#   bash esp32/hotspot.sh "NAME OF YOUR HOTSPOT"
#
# The password is asked for, never shown and never written to a file on the computer.
# It ends up only in the ESP32's own flash (NVS). Close any serial monitor first.
PORT=${PORT:-$(ls /dev/cu.usbserial-* /dev/ttyUSB* 2>/dev/null | head -1)}
[ -n "$PORT" ] || { echo "ESP32 not found. Is the USB cable plugged in? (or set PORT=/dev/...)"; exit 1; }
command -v lsof >/dev/null && lsof "$PORT" >/dev/null 2>&1 && { echo "$PORT is busy. Close the serial monitor first."; exit 1; }
[ -n "$1" ] || { echo 'usage: bash esp32/hotspot.sh "NAME OF YOUR HOTSPOT"'; exit 1; }
read -r -s -p "Hotspot password (not shown): " W; echo
[ ${#W} -ge 8 ] || { echo "A hotspot password has at least 8 characters."; exit 1; }
L=$(mktemp)
exec 3<>"$PORT"
if stty -f "$PORT" 115200 raw -echo 2>/dev/null; then :; else stty -F "$PORT" 115200 raw -echo; fi
cat <&3 >"$L" & C=$!
trap 'kill $C 2>/dev/null; rm -f "$L"' EXIT
echo "Waiting for the ESP32 to start ..."; sleep 7
printf 'ssid=%s\n' "$1" >&3; sleep 1
printf 'pass=%s\n' "$W" >&3; sleep 2; W=
# the firmware answers in German: "gespeichert" = saved, "WLAN verbunden" = Wi-Fi connected
[ "$(grep -ac 'gespeichert: ' "$L")" -ge 2 ] && echo "Name and password saved." || echo "Warning: the ESP32 did not confirm the save."
echo "Looking for the hotspot, up to 2 minutes. Keep the hotspot settings page open on the phone."
for _ in $(seq 1 60); do
    grep -aqE "WLAN verbunden|WLAN=verbunden" "$L" && { echo "Connected to the hotspot."; exit 0; }
    sleep 2
done
echo "Not connected."; grep -ao "WLAN getrennt (Grund [0-9]*)" "$L" | tail -1

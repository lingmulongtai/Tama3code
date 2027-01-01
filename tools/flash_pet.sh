#!/bin/sh
# Flash firmware/data/pet.bin to the `pet` partition (offset parsed from firmware/partitions.csv).
set -eu
here="$(cd "$(dirname "$0")/.." && pwd)"
port="${1:-$(ls /dev/cu.usbmodem* | head -1)}"
pet_offset="$(awk -F',' '$1 ~ /^pet[[:space:]]*$/ { gsub(/[[:space:]]/, "", $4); print $4; exit }' "$here/firmware/partitions.csv")"
pet_offset="${pet_offset:-0x620000}"
"$here/.venv/bin/python" "$HOME/.platformio/packages/tool-esptoolpy/esptool.py" \
  --chip esp32s3 --port "$port" --baud 921600 write_flash "$pet_offset" "$here/firmware/data/pet.bin"

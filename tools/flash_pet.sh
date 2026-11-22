#!/bin/sh
# Flash firmware/data/pet.bin to the `pet` partition (offset must match firmware/partitions.csv).
set -eu
here="$(cd "$(dirname "$0")/.." && pwd)"
port="${1:-$(ls /dev/cu.usbmodem* | head -1)}"
"$here/.venv/bin/python" "$HOME/.platformio/packages/tool-esptoolpy/esptool.py" \
  --chip esp32s3 --port "$port" --baud 921600 write_flash 0x310000 "$here/firmware/data/pet.bin"

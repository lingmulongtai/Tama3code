#!/usr/bin/env python3
"""Convert a Codex Pets spritesheet (v2 atlas) into a flat RGB565 blob for the firmware.

Atlas: 8 columns x 11 rows of 192x208 cells. Each row is one animation state with a
fixed frame count. Frames are composited onto black (the AMOLED shows black as "off").

Blob layout (little endian):
  magic  'PETB'          4 bytes
  w, h   uint16 x2       cell size
  nstate uint16
  per state: uint16 frame_count          (nstate entries)
  frames : RGB565 pixels, state-major, w*h*2 bytes each
"""
import json
import struct
import sys
from pathlib import Path

from PIL import Image

CELL_W, CELL_H = 192, 208
# Row order and frame counts of the v2 atlas (see firmware/src/pet.h for state ids).
STATES = [
    ("idle", 7), ("running-right", 8), ("running-left", 8), ("waving", 4),
    ("jumping", 5), ("failed", 8), ("waiting", 6), ("running", 6),
    ("review", 6), ("look-right", 8), ("look-left", 8),
]


def rgb565(r, g, b):
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def main(src, dst):
    im = Image.open(src).convert("RGBA")
    if im.size != (CELL_W * 8, CELL_H * len(STATES)):
        sys.exit(f"unexpected atlas size {im.size}; only the v2 (11-row) atlas is supported")
    black = Image.new("RGBA", im.size, (0, 0, 0, 255))
    black.alpha_composite(im)
    rgb = black.convert("RGB")

    out = bytearray(b"PETB")
    out += struct.pack("<HHH", CELL_W, CELL_H, len(STATES))
    for _, n in STATES:
        out += struct.pack("<H", n)
    for row, (_, n) in enumerate(STATES):
        for col in range(n):
            cell = rgb.crop((col * CELL_W, row * CELL_H, (col + 1) * CELL_W, (row + 1) * CELL_H))
            px = cell.tobytes()
            out += b"".join(struct.pack("<H", rgb565(px[i], px[i + 1], px[i + 2])) for i in range(0, len(px), 3))
    Path(dst).write_bytes(out)
    print(f"{dst}: {len(out)} bytes, {sum(n for _, n in STATES)} frames")


if __name__ == "__main__":
    src = sys.argv[1] if len(sys.argv) > 1 else "assets/pet-src/spritesheet.webp"
    dst = sys.argv[2] if len(sys.argv) > 2 else "firmware/data/pet.bin"
    Path(dst).parent.mkdir(parents=True, exist_ok=True)
    main(src, dst)

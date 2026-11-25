#!/usr/bin/env python3
"""Pack one or more Codex Pets spritesheets into the firmware's pet partition image.

Usage: convert_pet.py SLUG [SLUG ...] [-o firmware/data/pet.bin]
Each SLUG is read from assets/pet-src/<slug>/spritesheet.webp (tools/fetch_pet.sh puts it there).
The first pet is the default; the device's settings screen cycles through the rest.

Atlas: 8 columns of 192x208 cells, one row per animation state with a fixed frame count.
v2 atlases have 11 rows; older ones have 9 (no look-right / look-left), which the firmware
replaces with the idle animation. Frames are composited onto black (the AMOLED shows black as off).

Pack layout (little endian):
  'PETP'  u16 version (1)  u16 npets  u32 block_offset[npets]      (from the start of the pack)
  block:  char name[24]  u16 w  u16 h  u16 nstate  u16 bbox[4] (x, y, w, h: the drawn area of all frames)
          u16 frames[nstate]  (zero pad to 4 bytes)
          u32 frame_offset[total + 1]    (from the start of the block; the last one is the end)
          frames: zlib streams of w*h RGB565 pixels, state-major
"""
import argparse
import struct
import sys
import zlib
from pathlib import Path

from PIL import Image

CELL_W, CELL_H = 192, 208
# Row order and frame counts of the atlas (state ids match PetState in firmware/src/main.cpp).
STATES = [
    ("idle", 7), ("running-right", 8), ("running-left", 8), ("waving", 4),
    ("jumping", 5), ("failed", 8), ("waiting", 6), ("running", 6),
    ("review", 6), ("look-right", 8), ("look-left", 8),
]
PARTITION_SIZE = 0x700000  # `pet` in firmware/partitions.csv


def rgb565_frames(path):
    im = Image.open(path).convert("RGBA")
    rows = im.size[1] // CELL_H
    if im.size[0] != CELL_W * 8 or rows not in (9, 11) or im.size[1] % CELL_H:
        sys.exit(f"{path}: unexpected atlas size {im.size}")
    black = Image.new("RGBA", im.size, (0, 0, 0, 255))
    black.alpha_composite(im)
    rgb = black.convert("RGB")
    states = STATES[:rows]
    frames = []
    for row, (_, n) in enumerate(states):
        for col in range(n):
            px = rgb.crop((col * CELL_W, row * CELL_H, (col + 1) * CELL_W, (row + 1) * CELL_H)).tobytes()
            frames.append(b"".join(struct.pack("<H", ((px[i] & 0xF8) << 8) | ((px[i + 1] & 0xFC) << 3) | (px[i + 2] >> 3))
                                   for i in range(0, len(px), 3)))
    # the union over cells, in cell coordinates
    x0 = y0 = 10**9
    x1 = y1 = 0
    for row, (_, n) in enumerate(states):
        for col in range(n):
            b = rgb.crop((col * CELL_W, row * CELL_H, (col + 1) * CELL_W, (row + 1) * CELL_H)).getbbox()
            if b:
                x0, y0, x1, y1 = min(x0, b[0]), min(y0, b[1]), max(x1, b[2]), max(y1, b[3])
    if x1 <= x0:
        x0, y0, x1, y1 = 0, 0, CELL_W, CELL_H
    return [n for _, n in states], frames, (x0, y0, x1 - x0, y1 - y0)


def block(slug, path):
    counts, frames, bbox = rgb565_frames(path)
    name = slug.encode()[:23]
    head = name.ljust(24, b"\0") + struct.pack("<HHH", CELL_W, CELL_H, len(counts)) + struct.pack("<4H", *bbox)
    head += struct.pack(f"<{len(counts)}H", *counts)
    head += b"\0" * (-len(head) % 4)
    data = [zlib.compress(f, 9) for f in frames]
    offs, o = [], len(head) + 4 * (len(data) + 1)
    for d in data:
        offs.append(o)
        o += len(d)
    offs.append(o)
    out = head + struct.pack(f"<{len(offs)}I", *offs) + b"".join(data)
    return out + b"\0" * (-len(out) % 4)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("slugs", nargs="+")
    ap.add_argument("-o", "--out", default="firmware/data/pet.bin")
    a = ap.parse_args()
    blocks = []
    for s in a.slugs:
        b = block(s, Path("assets/pet-src") / s / "spritesheet.webp")
        print(f"{s}: {len(b)} bytes, drawn area {struct.unpack_from('<4H', b, 30)}")
        blocks.append(b)
    head = b"PETP" + struct.pack("<HH", 1, len(blocks))
    o = len(head) + 4 * len(blocks)
    offs = []
    for b in blocks:
        offs.append(o)
        o += len(b)
    out = head + struct.pack(f"<{len(offs)}I", *offs) + b"".join(blocks)
    if len(out) > PARTITION_SIZE:
        sys.exit(f"{len(out)} bytes does not fit the {PARTITION_SIZE}-byte pet partition: use fewer pets")
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    Path(a.out).write_bytes(out)
    print(f"{a.out}: {len(out)} bytes, {len(blocks)} pets")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Draws a key prompt in the style of inFAMOUS Second Son's touchpad icons (a thin ring with a
letter in it) and writes it as a BC3 .dds with every mip, for a texture replacement.

usage: make_keycap.py <letter> <out.dds> [--size 256] [--mips 9] [--flip-y]

The letters are drawn from strokes (lines and arcs), so no font or image library is needed.
--flip-y stores the picture upside down, as the game's UI textures are.
"""

from __future__ import annotations

import math
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from bc3_mip_chain import downsample, encode  # noqa: E402

COLOR = (246, 242, 238)

# Strokes in a box of 1 wide and 1 tall, y down: ("line", x0, y0, x1, y1) or
# ("arc", cx, cy, r, start_deg, end_deg), angles clockwise from +x.
LETTERS = {
    "B": [
        ("line", 0.0, 0.0, 0.0, 1.0),
        ("line", 0.0, 0.0, 0.5, 0.0),
        ("arc", 0.5, 0.24, 0.24, -90, 90),
        ("line", 0.5, 0.48, 0.0, 0.48),
        ("line", 0.0, 0.48, 0.56, 0.48),
        ("arc", 0.56, 0.74, 0.26, -90, 90),
        ("line", 0.56, 1.0, 0.0, 1.0),
    ],
    "Q": [
        ("arc", 0.5, 0.5, 0.5, 0, 360),
        ("line", 0.62, 0.72, 0.95, 1.05),
    ],
    "E": [
        ("line", 0.0, 0.0, 0.0, 1.0),
        ("line", 0.0, 0.0, 0.8, 0.0),
        ("line", 0.0, 0.5, 0.7, 0.5),
        ("line", 0.0, 1.0, 0.8, 1.0),
    ],
}


def segment_distance(px: float, py: float, x0: float, y0: float, x1: float, y1: float) -> float:
    dx, dy = x1 - x0, y1 - y0
    t = 0.0 if dx == dy == 0 else max(0.0, min(1.0, ((px - x0) * dx + (py - y0) * dy) / (dx * dx + dy * dy)))
    return math.hypot(px - (x0 + t * dx), py - (y0 + t * dy))


def arc_distance(px: float, py: float, cx: float, cy: float, r: float, a0: float, a1: float) -> float:
    angle = math.degrees(math.atan2(py - cy, px - cx))
    span = (a1 - a0) % 360 or 360
    if (angle - a0) % 360 <= span:
        return abs(math.hypot(px - cx, py - cy) - r)
    ends = [(cx + r * math.cos(math.radians(a)), cy + r * math.sin(math.radians(a))) for a in (a0, a1)]
    return min(math.hypot(px - x, py - y) for x, y in ends)


def draw(letter: str, size: int) -> list[list[tuple[int, int, int, int]]]:
    strokes = LETTERS[letter.upper()]
    center = size / 2
    ring_r, ring_w = size * 0.355, size * 0.032
    # The letter: 0.39 of the icon tall, stroke as thick as the game's Q.
    glyph_h = size * 0.39
    glyph_w = glyph_h * 0.62
    ox, oy = center - glyph_w / 2, center - glyph_h / 2
    stroke = size * 0.072
    samples = 4
    img = []
    for y in range(size):
        row = []
        for x in range(size):
            covered = 0
            for sy in range(samples):
                for sx in range(samples):
                    px = x + (sx + 0.5) / samples
                    py = y + (sy + 0.5) / samples
                    inside = abs(math.hypot(px - center, py - center) - ring_r) <= ring_w / 2
                    if not inside:
                        gx, gy = (px - ox) / glyph_w, (py - oy) / glyph_h
                        for s in strokes:
                            if s[0] == "line":
                                d = segment_distance(gx * glyph_w, gy * glyph_h, s[1] * glyph_w,
                                                     s[2] * glyph_h, s[3] * glyph_w, s[4] * glyph_h)
                            else:
                                # Arcs are drawn in the box scaled by its height, so they stay round.
                                d = arc_distance(gx * glyph_w, gy * glyph_h, s[1] * glyph_w,
                                                 s[2] * glyph_h, s[3] * glyph_h, s[4], s[5])
                            if d <= stroke / 2:
                                inside = True
                                break
                    covered += inside
            row.append((*COLOR, covered * 255 // (samples * samples)))
        img.append(row)
    return img


def main() -> int:
    args = sys.argv[1:]
    flip_y = "--flip-y" in args
    args = [a for a in args if a != "--flip-y"]
    size, mips = 256, 9
    if "--size" in args:
        i = args.index("--size")
        size = int(args[i + 1])
        del args[i:i + 2]
    if "--mips" in args:
        i = args.index("--mips")
        mips = int(args[i + 1])
        del args[i:i + 2]
    if len(args) != 2:
        print(__doc__)
        return 1
    letter, out_path = args
    img = draw(letter, size)
    if flip_y:
        img.reverse()
    payload = bytearray()
    for _ in range(mips):
        payload += encode(img)
        img = downsample(img)
    header = [0] * 32
    header[0], header[1] = 0x20534444, 124
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    header[3], header[4], header[5], header[7] = size, size, (size // 4) ** 2 * 16, mips
    header[19], header[20], header[21] = 32, 0x4, 0x30315844
    header[27] = 0x1000 | (0x8 | 0x400000 if mips > 1 else 0)
    with open(out_path, "wb") as out:
        out.write(struct.pack("<32I", *header) + struct.pack("<5I", 77, 3, 0, 1, 0) + payload)
    print(f"{out_path}: '{letter}' {size}x{size}, {mips} mips{', flipped' if flip_y else ''}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

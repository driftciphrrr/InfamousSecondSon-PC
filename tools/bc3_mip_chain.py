#!/usr/bin/env python3
"""Makes a full BC3 (DXT5) mip chain from the first mip of a BC3 .dds, for a texture replacement.

Texture dumps hold the game's whole mip chain. A picture swapped in only at the first mip still
shows the old one wherever the game draws it small, from the lower mips; this rebuilds every mip
from the first (box filtered) and writes a DX10 .dds of the same size and format.

usage: bc3_mip_chain.py <in.dds> <out.dds> [num mips, default: as many as the input has] [--flip-y]

--flip-y turns the picture upside down: the game's UI textures are stored that way, so a picture
drawn upright needs it.
"""

from __future__ import annotations

import struct
import sys


def decode_block(blk: bytes) -> list[tuple[int, int, int, int]]:
    a0, a1 = blk[0], blk[1]
    abits = int.from_bytes(blk[2:8], "little")
    alpha = [a0, a1]
    if a0 > a1:
        alpha += [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
    else:
        alpha += [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
    c0, c1, cbits = struct.unpack_from("<HHI", blk, 8)

    def rgb(c: int) -> tuple[int, int, int]:
        return (c >> 11) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31

    p0, p1 = rgb(c0), rgb(c1)
    cols = [p0, p1, tuple((2 * a + b) // 3 for a, b in zip(p0, p1)),
            tuple((a + 2 * b) // 3 for a, b in zip(p0, p1))]
    return [(*cols[(cbits >> (2 * i)) & 3], alpha[(abits >> (3 * i)) & 7]) for i in range(16)]


def decode(data: bytes, w: int, h: int) -> list[list[tuple[int, int, int, int]]]:
    out = [[(0, 0, 0, 0)] * w for _ in range(h)]
    pos = 0
    for by in range((h + 3) // 4):
        for bx in range((w + 3) // 4):
            for i, px in enumerate(decode_block(data[pos:pos + 16])):
                x, y = bx * 4 + i % 4, by * 4 + i // 4
                if x < w and y < h:
                    out[y][x] = px
            pos += 16
    return out


def to565(c: tuple[int, int, int]) -> int:
    return ((c[0] * 31 + 127) // 255) << 11 | ((c[1] * 63 + 127) // 255) << 5 | (c[2] * 31 + 127) // 255


def encode_block(px: list[tuple[int, int, int, int]]) -> bytes:
    # Alpha: min/max endpoints, 8 interpolated levels.
    alphas = [p[3] for p in px]
    a0, a1 = max(alphas), min(alphas)
    levels = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
    abits = 0
    for i, a in enumerate(alphas):
        abits |= min(range(8), key=lambda k: abs(levels[k] - a)) << (3 * i)
    # Color: the brightest and darkest of the visible pixels as endpoints.
    visible = [p for p in px if p[3] > 8] or px
    lum = lambda p: p[0] * 3 + p[1] * 6 + p[2]
    hi, lo = max(visible, key=lum)[:3], min(visible, key=lum)[:3]
    c0, c1 = to565(hi), to565(lo)
    if c0 < c1:
        c0, c1, hi, lo = c1, c0, lo, hi
    if c0 == c1:
        cbits = 0
    else:
        cols = [hi, lo, tuple((2 * a + b) // 3 for a, b in zip(hi, lo)),
                tuple((a + 2 * b) // 3 for a, b in zip(hi, lo))]
        cbits = 0
        for i, p in enumerate(px):
            k = min(range(4), key=lambda k: sum((p[j] - cols[k][j]) ** 2 for j in range(3)))
            cbits |= k << (2 * i)
    return bytes([a0, a1]) + abits.to_bytes(6, "little") + struct.pack("<HHI", c0, c1, cbits)


def encode(img: list[list[tuple[int, int, int, int]]]) -> bytes:
    h, w = len(img), len(img[0])
    out = bytearray()
    for by in range((h + 3) // 4):
        for bx in range((w + 3) // 4):
            px = [img[min(h - 1, by * 4 + i // 4)][min(w - 1, bx * 4 + i % 4)] for i in range(16)]
            out += encode_block(px)
    return bytes(out)


def downsample(img: list[list[tuple[int, int, int, int]]]) -> list[list[tuple[int, int, int, int]]]:
    h, w = len(img), len(img[0])
    nh, nw = max(1, h // 2), max(1, w // 2)
    out = []
    for y in range(nh):
        row = []
        for x in range(nw):
            px = [img[min(h - 1, 2 * y + dy)][min(w - 1, 2 * x + dx)] for dy in (0, 1) for dx in (0, 1)]
            # Alpha-weighted color, so transparent texels don't darken the edges.
            a = sum(p[3] for p in px)
            rgb = [sum(p[j] * p[3] for p in px) // a if a else 0 for j in range(3)]
            row.append((*rgb, a // 4))
        out.append(row)
    return out


def main() -> int:
    flip_y = "--flip-y" in sys.argv
    args = [a for a in sys.argv[1:] if a != "--flip-y"]
    if len(args) < 2:
        print(__doc__)
        return 1
    data = open(args[0], "rb").read()
    h, w = struct.unpack_from("<II", data, 12)
    in_mips = max(1, struct.unpack_from("<I", data, 28)[0])
    num_mips = int(args[2]) if len(args) > 2 else in_mips
    offset = 148 if data[84:88] == b"DX10" else 128
    img = decode(data[offset:], w, h)
    if flip_y:
        img.reverse()
    payload = bytearray()
    for _ in range(num_mips):
        payload += encode(img)
        img = downsample(img)
    header = [0] * 32
    header[0], header[1] = 0x20534444, 124
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    header[3], header[4], header[5], header[7] = h, w, (w // 4) * (h // 4) * 16, num_mips
    header[19], header[20], header[21] = 32, 0x4, 0x30315844
    header[27] = 0x1000 | (0x8 | 0x400000 if num_mips > 1 else 0)
    dx10 = [77, 3, 0, 1, 0]  # BC3_UNORM, 2D
    with open(args[1], "wb") as out:
        out.write(struct.pack("<32I", *header) + struct.pack("<5I", *dx10) + payload)
    print(f"{args[1]}: {w}x{h}, {num_mips} mips, {len(payload)} bytes{', flipped' if flip_y else ''}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

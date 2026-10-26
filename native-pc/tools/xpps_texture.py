#!/usr/bin/env python3
"""Decode GCN texture descriptors (T#) in KCAP/.xpps resources.

Texture sections (types 0x10 and 0x03, 0x60 bytes) hold an 8-dword T# at
+0x28 whose base (dword0) is a data offset relocated through ILNK kind 4.
Fields follow the AMD GCN image resource layout:
  dw1 [20:25] data format, [26:29] number format
  dw2 [0:13] width-1, [14:27] height-1
  dw3 [0:11] dst_sel, [12:15] base level, [16:19] last level,
      [20:24] tiling index, [28:31] type (9 = 2D)
  dw4 [0:12] depth-1, [13:26] pitch-1
Read-only. PNG export of decoded texels is for local inspection only.
"""
from __future__ import annotations

import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_pack  # noqa: E402

DFMT = {1: '8', 2: '16', 3: '8_8', 4: '32', 5: '16_16', 6: '10_11_11', 7: '11_11_10', 8: '10_10_10_2',
        9: '2_10_10_10', 10: '8_8_8_8', 11: '32_32', 12: '16_16_16_16', 13: '32_32_32', 14: '32_32_32_32',
        16: '5_6_5', 17: '1_5_5_5', 18: '5_5_5_1', 19: '4_4_4_4', 20: '8_24', 21: '24_8', 22: 'X24_8_32',
        35: 'BC1', 36: 'BC2', 37: 'BC3', 38: 'BC4', 39: 'BC5', 40: 'BC6', 41: 'BC7'}
NFMT = {0: 'unorm', 1: 'snorm', 4: 'uint', 5: 'sint', 7: 'float', 9: 'srgb'}


class Texture:
    def __init__(self, pk, site):
        self.site = site
        w = struct.unpack_from('<8I', pk.raw, pk.data_start + site)
        self.words = w
        self.base = w[0] | ((w[1] & 0xFF) << 32)
        self.dfmt = (w[1] >> 20) & 0x3F
        self.nfmt = (w[1] >> 26) & 0xF
        self.width = (w[2] & 0x3FFF) + 1
        self.height = ((w[2] >> 14) & 0x3FFF) + 1
        self.dst_sel = [(w[3] >> (3 * i)) & 7 for i in range(4)]
        self.base_level = (w[3] >> 12) & 0xF
        self.last_level = (w[3] >> 16) & 0xF
        self.tiling = (w[3] >> 20) & 0x1F
        self.type = (w[3] >> 28) & 0xF
        self.depth = (w[4] & 0x1FFF) + 1
        self.pitch = ((w[4] >> 13) & 0x3FFF) + 1
        self.hash = struct.unpack_from('<Q', pk.raw, pk.data_start + site + 0x10)[0]

    def fmt(self):
        return f'{DFMT.get(self.dfmt, self.dfmt)}/{NFMT.get(self.nfmt, self.nfmt)}'


def find_textures(pk):
    out = []
    for site in pk.reloc_groups.get(4, []):
        sec = pk.section_at(site)
        if sec and sec.type in (0x10, 0x03) and site - sec.offset == 0x28:
            out.append(Texture(pk, site))
    return out


BLOCK_BYTES = {35: 8, 36: 16, 37: 16, 38: 8, 39: 16, 40: 16, 41: 16}  # BC1..BC7
ELEM_BYTES = {10: 4, 1: 1, 3: 2, 12: 8}


def thin_micro_index(x, y):
    """Element index inside an 8x8 thin micro tile: bits x0 y0 x1 y1 x2 y2."""
    return ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3))


def detile_1d_thin(data, elems_w, elems_h, pitch_elems, elem_bytes):
    """Tiling index 13 (1D tiled thin): 8x8-element micro tiles, row-major."""
    tiles_per_row = (pitch_elems + 7) // 8
    tile_bytes = 64 * elem_bytes
    out = bytearray(elems_w * elems_h * elem_bytes)
    for y in range(elems_h):
        for x in range(elems_w):
            src = ((y // 8) * tiles_per_row + x // 8) * tile_bytes + thin_micro_index(x % 8, y % 8) * elem_bytes
            dst = (y * elems_w + x) * elem_bytes
            out[dst:dst + elem_bytes] = data[src:src + elem_bytes]
    return out


def _bc1_colors(c0, c1, force4=False):
    def rgb(c):
        return ((c >> 11) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31)
    a, b = rgb(c0), rgb(c1)
    if c0 > c1 or force4:
        return [a + (255,), b + (255,), tuple((2 * x + y) // 3 for x, y in zip(a, b)) + (255,),
                tuple((x + 2 * y) // 3 for x, y in zip(a, b)) + (255,)]
    return [a + (255,), b + (255,), tuple((x + y) // 2 for x, y in zip(a, b)) + (255,), (0, 0, 0, 0)]


def _bc4_values(blk):
    a0, a1 = blk[0], blk[1]
    bits = int.from_bytes(blk[2:8], 'little')
    if a0 > a1:
        pal = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
    else:
        pal = [a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
    return [pal[(bits >> (3 * i)) & 7] for i in range(16)]


def decode_rgba(tex, linear, bw, bh):
    """Decode linear (detiled) BC/RGBA8 data of bw x bh elements to RGBA rows."""
    w, h = tex.width, tex.height
    px = bytearray(w * h * 4)
    def put(x, y, c):
        if x < w and y < h:
            px[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes(c)
    if tex.dfmt == 10:
        for y in range(h):
            for x in range(w):
                put(x, y, linear[(y * bw + x) * 4:(y * bw + x) * 4 + 4])
        return px
    bb = BLOCK_BYTES[tex.dfmt]
    for by in range(bh):
        for bx in range(bw):
            blk = linear[(by * bw + bx) * bb:(by * bw + bx + 1) * bb]
            if tex.dfmt == 35:
                c0, c1, idx = struct.unpack('<HHI', blk)
                pal = _bc1_colors(c0, c1)
                cols = [pal[(idx >> (2 * i)) & 3] for i in range(16)]
            elif tex.dfmt == 37:
                alpha = _bc4_values(blk[:8])
                c0, c1, idx = struct.unpack('<HHI', blk[8:])
                pal = _bc1_colors(c0, c1, True)
                cols = [pal[(idx >> (2 * i)) & 3][:3] + (alpha[i],) for i in range(16)]
            elif tex.dfmt == 38:
                v = _bc4_values(blk)
                cols = [(a, a, a, 255) for a in v]
            elif tex.dfmt == 39:
                r, g = _bc4_values(blk[:8]), _bc4_values(blk[8:])
                cols = [(r[i], g[i], 255, 255) for i in range(16)]
            else:
                raise ValueError(f'unsupported format {tex.fmt()}')
            for i, c in enumerate(cols):
                put(bx * 4 + (i % 4), by * 4 + i // 4, c)
    return px


def export_png(pk, tex, path):
    """Detile and decode mip 0 of `tex` to a PNG at `path` (local use only)."""
    import zlib
    if tex.tiling != 13:
        raise ValueError(f'tiling index {tex.tiling} not supported')
    if tex.dfmt in BLOCK_BYTES:
        bw, bh, pitch, eb = (tex.width + 3) // 4, (tex.height + 3) // 4, (tex.pitch + 3) // 4, BLOCK_BYTES[tex.dfmt]
    else:
        bw, bh, pitch, eb = tex.width, tex.height, tex.pitch, 4
    size = ((pitch + 7) // 8 * 8) * ((bh + 7) // 8 * 8) * eb
    data = bytes(pk.raw[pk.data_start + tex.base: pk.data_start + tex.base + size])
    linear = detile_1d_thin(data, bw, bh, pitch, eb)
    px = decode_rgba(tex, linear, bw, bh)
    rows = b''.join(b'\x00' + bytes(px[y * tex.width * 4:(y + 1) * tex.width * 4]) for y in range(tex.height))
    def chunk(t, c):
        return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c) & 0xffffffff)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', tex.width, tex.height, 8, 6, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(rows, 6)) + chunk(b'IEND', b''))


def main(paths):
    if len(paths) == 3 and paths[1].startswith('0x'):
        pk = xpps_pack.load(paths[0])
        tex = next(t for t in find_textures(pk) if t.site == int(paths[1], 16))
        export_png(pk, tex, paths[2])
        print(f'wrote {paths[2]} ({tex.fmt()} {tex.width}x{tex.height})')
        return
    fmts = collections.Counter()
    tiles = collections.Counter()
    for p in paths:
        pk = xpps_pack.load(p)
        texs = find_textures(pk)
        for t in texs:
            fmts[t.fmt()] += 1
            tiles[(t.tiling, t.fmt())] += 1
        if len(paths) == 1:
            for t in texs[:40]:
                print(f'0x{t.site:06x} base 0x{t.base:07x} {t.fmt():12s} {t.width}x{t.height} pitch {t.pitch} '
                      f'mips {t.base_level}-{t.last_level} tiling {t.tiling} type {t.type} sel {t.dst_sel}')
        print(f'{os.path.basename(p)}: {len(texs)} textures')
    print('formats:', fmts.most_common())
    print('tiling x format:', tiles.most_common(20))


if __name__ == '__main__':
    main(sys.argv[1:])

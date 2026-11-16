#!/usr/bin/env python3
"""Makes this app's replacements for the game's d-pad prompt pictures (BC3 HUD textures in
core_common.sprig.xpps): each d-pad arm gets the numpad key that presses it (8 up, 4 left,
6 right, 2 down; GetInfamousSecondSonKbmBindings in src/input/input_handler.cpp).

- ebe75221c2e5f630 256x256: the mission wheel, up petal lit ("Start Mission")
- 5044afccba37eafa 256x256: the mission wheel, left and right petals lit (pick a mission)
- b33ad6710a87d0ea 64x64: white d-pad on a red splash, down arm lit (evil karma)
- 1b90c8fc8d49b2c1 64x64: white d-pad on a blue splash, down arm lit (good karma)

The pictures are read from the game's own archive (never written): the texture's record gives
its payload, whose first mip is un-tiled from the game's 8x8-block Morton tiles. The key the app
looks the texture up by (texture_replacer.cpp) is XXH3-64 of the payload as the game uploads
it: every mip, each at least one 32x32 tile; checked against 407ccf097d0c8abc, the square
prompt of make_prompt_replacements.py.

usage: py -I make_dpad_replacements.py <game folder> <out dir>   (needs Pillow and xxhash)
Writes <key>_kbm.dds (DX10 BC3, full mip chain) for app/resources/tex_replace/dds.
"""

from __future__ import annotations

import io
import mmap
import struct
import sys
from pathlib import Path

import xxhash
from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).parent))
from make_prompt_replacements import write_dds  # noqa: E402

FONT = "C:/Windows/Fonts/bahnschrift.ttf"
SCALE = 4
BC3 = 8  # the record's format byte for BC3

# asset id in the archive -> (key the app finds it by, arm centres from the middle as a
# fraction of the size, digit height as a fraction of the size); pictures upright.
TEXTURES = {
    0x61D67BED5E942F8D: (0xEBE75221C2E5F630, 0.158, 0.105),
    0x6AFEFCF5AFD59C74: (0x5044AFCCBA37EAFA, 0.158, 0.105),
    0x36A55741A1686EB4: (0xB33AD6710A87D0EA, 0.175, 0.145),
    0xA5C73639A94BAA99: (0x1B90C8FC8D49B2C1, 0.175, 0.145),
}
KEYS = {(0, -1): "8", (-1, 0): "4", (1, 0): "6", (0, 1): "2"}
SQUARE_PROMPT = (0x41003F3CFD8746A5, 0x407CCF097D0C8ABC)


def find_record(pack: mmap.mmap, asset: int) -> tuple[int, int, int]:
    """(width, height, payload offset) of the asset's BC3 texture record."""
    needle = struct.pack("<Q", asset)
    data_base = struct.unpack_from("<I", pack, 40)[0]
    found = []
    at = pack.find(needle)
    while at >= 0:
        record = at - 72
        if record >= 0 and pack[at + 9] == BC3:
            dims = struct.unpack_from("<I", pack, record + 48)[0]
            w, h = (dims & 0x3FFF) + 1, ((dims >> 14) & 0x3FFF) + 1
            found.append((w, h, data_base + struct.unpack_from("<I", pack, record + 40)[0]))
        at = pack.find(needle, at + 1)
    if len(found) != 1:
        raise SystemExit(f"{asset:016x}: {len(found)} BC3 texture records, expected one")
    return found[0]


def chain_size(w: int, h: int) -> int:
    size = 0
    while True:
        size += (max(w, 32) // 4) * (max(h, 32) // 4) * 16
        if w == 1 and h == 1:
            return size
        w, h = max(w // 2, 1), max(h // 2, 1)


def untile(tiled: bytes, w: int, h: int) -> bytes:
    """The game's 8x8-block Morton tiles back to rows of 16-byte BC3 blocks."""
    blocks_w = w // 4
    out = bytearray(len(tiled))
    source = 0
    for tile_y in range(h // 32):
        for tile_x in range(w // 32):
            for morton in range(64):
                x = y = 0
                for bit in range(3):
                    x |= ((morton >> (2 * bit)) & 1) << bit
                    y |= ((morton >> (2 * bit + 1)) & 1) << bit
                dest = (tile_y * 8 + y) * blocks_w + tile_x * 8 + x
                out[dest * 16:dest * 16 + 16] = tiled[source * 16:source * 16 + 16]
                source += 1
    return bytes(out)


def decode_mip0(pack: mmap.mmap, w: int, h: int, offset: int) -> Image.Image:
    linear = untile(pack[offset:offset + w * h], w, h)
    header = [0] * 32
    header[0], header[1], header[2] = 0x20534444, 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000
    header[3], header[4], header[5] = h, w, len(linear)
    header[19], header[20], header[21], header[27] = 32, 0x4, 0x35545844, 0x1000  # DXT5
    return Image.open(io.BytesIO(struct.pack("<32I", *header) + linear)).convert("RGBA")


def label(img: Image.Image, arm: float, digit_h: float) -> Image.Image:
    """Upright picture -> the numpad digit drawn on each arm, dark on a light arm and light on
    a dark one."""
    w, h = img.size
    mask = Image.new("L", (w * SCALE, h * SCALE), 0)
    ink = Image.new("RGBA", img.size, (0, 0, 0, 0))
    font = ImageFont.truetype(FONT, int(h * digit_h * SCALE * 1.35))
    try:
        font.set_variation_by_name("Bold")
    except Exception:
        pass
    for (dx, dy), digit in KEYS.items():
        cx, cy = w / 2 + dx * arm * w, h / 2 + dy * arm * h
        # The arm's colour round its middle: dark ink on grey, white and yellow arms, light on
        # dark arms and the red and blue lit petals.
        reach = max(1, w // 64)
        box = img.crop((int(cx) - reach, int(cy) - reach, int(cx) + reach + 1, int(cy) + reach + 1))
        r, g, b, _ = box.resize((1, 1), Image.BOX).getpixel((0, 0))
        lum = 0.299 * r + 0.587 * g + 0.114 * b
        sat = (max(r, g, b) - min(r, g, b)) / max(r, g, b, 1)
        dark = lum > 150 or (lum > 100 and sat < 0.35)
        one = Image.new("L", mask.size, 0)
        d = ImageDraw.Draw(one)
        l, t, rr, bb = d.textbbox((0, 0), digit, font=font)
        d.text((cx * SCALE - (l + rr) / 2, cy * SCALE - (t + bb) / 2), digit, font=font, fill=255)
        alpha = one.resize(img.size, Image.LANCZOS)
        color = (18, 16, 16) if dark else (246, 244, 240)
        layer = Image.new("RGBA", img.size, color + (0,))
        layer.putalpha(alpha)
        ink.alpha_composite(layer)
    out = img.copy()
    out.alpha_composite(ink)
    return out


def main() -> None:
    game, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    with open(game / "art" / "cache" / "core_common.sprig.xpps", "rb") as f:
        pack = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        asset, key = SQUARE_PROMPT
        w, h, offset = find_record(pack, asset)
        if xxhash.xxh3_64_intdigest(pack[offset:offset + chain_size(w, h)]) != key:
            raise SystemExit("the key check against the square prompt failed: keys would be wrong")
        for asset, (key, arm, digit_h) in TEXTURES.items():
            w, h, offset = find_record(pack, asset)
            found = xxhash.xxh3_64_intdigest(pack[offset:offset + chain_size(w, h)])
            if found != key:
                raise SystemExit(f"{asset:016x}: key {found:016x}, expected {key:016x}")
            # Stored upside down; edited upright.
            img = label(decode_mip0(pack, w, h, offset).transpose(Image.FLIP_TOP_BOTTOM), arm,
                        digit_h)
            img.save(out / f"{key:016x}_preview.png")
            mips = w.bit_length()  # down to 1x1, as the game's
            write_dds(img.transpose(Image.FLIP_TOP_BOTTOM), mips, out / f"{key:016x}_kbm.dds")
            print(f"{key:016x}", img.size, mips)


if __name__ == "__main__":
    main()

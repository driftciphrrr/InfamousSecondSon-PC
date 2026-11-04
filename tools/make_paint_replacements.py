#!/usr/bin/env python3
"""Makes this app's replacements for the stencil painting prompts' pictures from their dumps.

- 4ef27c92d2ac27c3 256x256: a hand holding the controller sideways -> mouse and Delete key
- 2fa57e32ce736e63 1024x256: Delsin shaking the controller, three frames -> a Delete key in his hand

usage: py -I make_paint_replacements.py <dump dir> <out dir>
Writes <hash>_kbm.dds (DX10 BC3, the dump's mip count) for <user dir>/textures/replace.
"""

from __future__ import annotations

import random
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).parent))
from make_kbm_icons import mouse  # noqa: E402
from make_prompt_replacements import tinted, write_dds  # noqa: E402

INK = (14, 12, 10)
PAPER = (245, 242, 238)
SQUARE = (32, 47, 234, 203)  # The yellow square in the upright sideways picture.
# The controller in each upright shake frame: its centre, found by eye on the dump.
SHAKE_PADS = [(57, 115), (304, 135), (557, 160)]


def dump_mips(path: Path) -> int:
    with open(path, "rb") as dds:
        return max(struct.unpack("<32I", dds.read(128))[7], 1)


def is_yellow(p: tuple[int, int, int, int]) -> bool:
    return p[3] > 100 and p[0] > 150 and p[1] > 100 and p[2] < 110 and p[0] - p[1] < 120


def font(size: int) -> ImageFont.FreeTypeFont:
    return ImageFont.truetype("C:/Windows/Fonts/bahnschrift.ttf", size)


def key_cap(draw: ImageDraw.ImageDraw, box, label: str, size: int, fill, text) -> None:
    draw.rounded_rectangle(box, radius=max(3, (box[3] - box[1]) // 6), fill=fill)
    cx, cy = (box[0] + box[2]) / 2, (box[1] + box[3]) / 2
    draw.text((cx, cy), label, font=font(size), fill=text, anchor="mm")


def sideways(dump: Path) -> Image.Image:
    img = Image.open(dump).convert("RGBA").transpose(Image.FLIP_TOP_BOTTOM)
    w, h = img.size
    x0, y0, x1, y1 = SQUARE
    px = img.load()
    # Yellow pixels of the painted square stand in for the hand and pad over it, for the same
    # spray texture; what stuck out of the square goes.
    yellow = [px[x, y] for y in range(y0, y1) for x in range(x0, x1) if is_yellow(px[x, y])]
    rng = random.Random(4)
    for y in range(h):
        for x in range(w):
            if is_yellow(px[x, y]):
                continue
            if x0 <= x < x1 and y0 <= y < y1:
                px[x, y] = rng.choice(yellow)
            elif px[x, y][3] > 0 and max(px[x, y][:3]) - min(px[x, y][:3]) < 70:
                px[x, y] = px[x, y][:3] + (0,)
    icon = tinted(mouse(100, 100, "move"), INK)  # The can is aimed by moving the mouse.
    img.alpha_composite(icon, (x0 + 8, (y0 + y1) // 2 - 50))
    draw = ImageDraw.Draw(img)
    key_cap(draw, (x0 + 110, (y0 + y1) // 2 - 28, x1 - 8, (y0 + y1) // 2 + 28), "DEL", 34, INK,
            (250, 180, 20))
    return img.transpose(Image.FLIP_TOP_BOTTOM)


def shake(dump: Path) -> Image.Image:
    img = Image.open(dump).convert("RGBA").transpose(Image.FLIP_TOP_BOTTOM)
    draw = ImageDraw.Draw(img)
    for cx, cy in SHAKE_PADS:
        key_cap(draw, (cx - 27, cy - 18, cx + 27, cy + 18), "DEL", 22, PAPER, INK)
    return img.transpose(Image.FLIP_TOP_BOTTOM)


def main() -> None:
    dump, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    for key, stem, make in [
        ("4ef27c92d2ac27c3", "4ef27c92d2ac27c3_256x256_Bc3UnormBlock", sideways),
        ("2fa57e32ce736e63", "2fa57e32ce736e63_1024x256_Bc3UnormBlock", shake),
    ]:
        img = make(dump / f"{stem}.png")
        mips = dump_mips(dump / f"{stem}.dds")
        img.transpose(Image.FLIP_TOP_BOTTOM).save(out / f"{key}_preview.png")
        write_dds(img, mips, out / f"{key}_kbm.dds")
        print(key, img.size, mips)


if __name__ == "__main__":
    main()

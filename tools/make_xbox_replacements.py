#!/usr/bin/env python3
"""Xbox versions of the shipped keyboard prompt pictures (app/resources/tex_replace/dds): the key
painted there becomes the Xbox button. The D-pad pictures need none, the game's own fit.

usage: python -I make_xbox_replacements.py <app/resources/tex_replace/dds>
Writes <dir>/xbox/<hash>_xbox.dds (DX10 BC3).
"""

from __future__ import annotations

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).parent))
from make_kbm_icons import view_button  # noqa: E402
from make_prompt_replacements import tinted, write_dds  # noqa: E402

INK = (14, 12, 10, 255)
PAPER = (245, 242, 238, 255)


def font(size: int) -> ImageFont.FreeTypeFont:
    return ImageFont.truetype("C:/Windows/Fonts/bahnschrift.ttf", size)


def letter(d: ImageDraw.ImageDraw, at, text: str, size: int, fill) -> None:
    d.text(at, text, font=font(size), fill=fill, anchor="mm")


def square(img: Image.Image) -> None:  # heal / execute: X
    d = ImageDraw.Draw(img)
    cx, cy, r = 68, 128 - 53, 37
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(12, 8, 8, 255))
    letter(d, (cx, cy), "X", 58, (225, 38, 36, 255))


def triangle(img: Image.Image) -> None:  # subdue: Y
    d = ImageDraw.Draw(img)
    cx, cy, r = 64, 63, 39
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(4, 6, 10, 255))
    letter(d, (cx, cy), "Y", 60, (64, 140, 225, 255))


def aim(img: Image.Image) -> None:  # LT
    d = ImageDraw.Draw(img)
    h = img.size[1]
    box = (34, h - 154, 102, h - 92)
    d.rectangle(box, fill=img.getpixel((34, h - 124))[:3] + (255,))
    letter(d, ((box[0] + box[2]) // 2, (box[1] + box[3]) // 2), "LT", 50, PAPER)


def spray(img: Image.Image) -> None:  # RT
    d = ImageDraw.Draw(img)
    box = (34, 102, 102, 164)
    d.rectangle(box, fill=img.getpixel((34, 132))[:3] + (255,))
    letter(d, (68, 133), "RT", 50, PAPER)


def touchpad(img: Image.Image) -> None:  # drain, fingerprint: View
    img.paste((0, 0, 0, 0), (0, 0, *img.size))
    icon = tinted(view_button(176, 176), PAPER[:3])
    img.alpha_composite(icon, (128 - 88, 128 - 88))


def sideways(img: Image.Image) -> None:  # the can goes out by itself; the right stick aims it
    d = ImageDraw.Draw(img)
    cx, cy = (32 + 234) // 2, (47 + 203) // 2
    d.rounded_rectangle((cx - 57, cy - 57, cx + 57, cy + 57), radius=18, fill=(250, 180, 20, 255))
    d.ellipse((cx - 50, cy - 50, cx + 50, cy + 50), outline=INK, width=8)
    d.ellipse((cx - 34, cy - 34, cx + 34, cy + 34), fill=INK)
    letter(d, (cx, cy), "RS", 38, (250, 180, 20, 255))


def shake(img: Image.Image) -> None:  # Y held
    d = ImageDraw.Draw(img)
    for cx, cy in [(57, 115), (304, 135), (557, 160)]:
        d.rounded_rectangle((cx - 27, cy - 18, cx + 27, cy + 18), radius=6, fill=PAPER)
        d.ellipse((cx - 16, cy - 16, cx + 16, cy + 16), fill=INK)
        letter(d, (cx, cy), "Y", 24, PAPER)


def main() -> None:
    src = Path(sys.argv[1])
    out = src / "xbox"
    out.mkdir(exist_ok=True)
    for name, make, mips in [
        ("407ccf097d0c8abc_kbm", square, 8),
        ("7cfb3ffaa637b81f_kbm", triangle, 8),
        ("54ef48c24738b708_kbm", aim, 9),
        ("cc2070fa955f1b8e_kbm", spray, 9),
        ("1ea93b141ceb649d_drain_q", touchpad, 9),
        ("c708cd3d4c3e9e49_fingerprint_q", touchpad, 9),
        ("4ef27c92d2ac27c3_kbm", sideways, 9),
        ("2fa57e32ce736e63_kbm", shake, 11),
    ]:
        img = Image.open(src / f"{name}.dds").convert("RGBA").transpose(Image.FLIP_TOP_BOTTOM)
        make(img)
        write_dds(img.transpose(Image.FLIP_TOP_BOTTOM), mips, out / f"{name[:16]}_xbox.dds")
        print(name, img.size)


if __name__ == "__main__":
    main()

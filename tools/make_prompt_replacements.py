#!/usr/bin/env python3
"""Makes this app's replacements for the game's big red button prompts (BC3 textures outside the
UI atlas) from their texture dumps: the button's sign is painted over and our mouse icon drawn in.

- 407ccf097d0c8abc 128x128: red square in a black disc (heal / execute) -> left mouse button
- 54ef48c24738b708 128x256: white L2 on a red tag (aim) -> right mouse button
- cc2070fa955f1b8e 128x256: white R2 on the same tag (graffiti: spray) -> left mouse button

usage: py -I make_prompt_replacements.py <dump dir> <out dir>
Writes <hash>_kbm.dds (DX10 BC3, full mip chain) for <user dir>/textures/replace.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).parent))
from bc3_mip_chain import downsample, encode  # noqa: E402
from make_kbm_icons import mouse  # noqa: E402


def write_dds(img: Image.Image, mips: int, path: Path) -> None:
    w, h = img.size
    rows = [[img.getpixel((x, y)) for x in range(w)] for y in range(h)]
    payload = bytearray()
    for _ in range(mips):
        payload += encode(rows)
        rows = downsample(rows)
    header = [0] * 32
    header[0], header[1] = 0x20534444, 124
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    header[3], header[4], header[5], header[7] = h, w, (w // 4) * (h // 4) * 16, mips
    header[19], header[20], header[21] = 32, 0x4, 0x30315844
    header[27] = 0x1000 | (0x8 | 0x400000 if mips > 1 else 0)
    with open(path, "wb") as out:
        out.write(struct.pack("<32I", *header) + struct.pack("<5I", 77, 3, 0, 1, 0) + payload)


def tinted(icon: Image.Image, color: tuple[int, int, int]) -> Image.Image:
    out = Image.new("RGBA", icon.size, color + (0,))
    out.putalpha(icon.getchannel("A"))
    return out


def square_prompt(dump: Path) -> tuple[Image.Image, int]:
    # Dumps are stored upside down; edited upright.
    img = Image.open(dump).convert("RGBA").transpose(Image.FLIP_TOP_BOTTOM)
    d = ImageDraw.Draw(img)
    cx, cy, r = 68, 128 - 53, 37
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(12, 8, 8, 255))
    icon = tinted(mouse(56, 56, "left"), (225, 38, 36))
    img.alpha_composite(icon, (cx - 28, cy - 28))
    return img.transpose(Image.FLIP_TOP_BOTTOM), 8


def aim_prompt(dump: Path) -> tuple[Image.Image, int]:
    img = Image.open(dump).convert("RGBA").transpose(Image.FLIP_TOP_BOTTOM)
    w, h = img.size
    d = ImageDraw.Draw(img)
    # The tag's red, sampled beside the sign.
    red = img.getpixel((34, h - 124))
    box = (34, h - 154, 102, h - 92)
    d.rectangle(box, fill=red[:3] + (255,))
    icon = tinted(mouse(60, 60, "right"), (245, 242, 238))
    img.alpha_composite(icon, ((box[0] + box[2]) // 2 - 30, (box[1] + box[3]) // 2 - 30))
    return img.transpose(Image.FLIP_TOP_BOTTOM), 9


def spray_prompt(dump: Path) -> tuple[Image.Image, int]:
    img = Image.open(dump).convert("RGBA").transpose(Image.FLIP_TOP_BOTTOM)
    d = ImageDraw.Draw(img)
    box = (34, 102, 102, 164)
    d.rectangle(box, fill=img.getpixel((34, 132))[:3] + (255,))
    icon = tinted(mouse(60, 60, "left"), (245, 242, 238))
    img.alpha_composite(icon, (68 - 30, 133 - 30))
    return img.transpose(Image.FLIP_TOP_BOTTOM), 9


def main() -> None:
    dump, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    for key, name, make in [
        ("407ccf097d0c8abc", "407ccf097d0c8abc_128x128_Bc3UnormBlock.png", square_prompt),
        ("54ef48c24738b708", "54ef48c24738b708_128x256_Bc3UnormBlock.png", aim_prompt),
        ("cc2070fa955f1b8e", "cc2070fa955f1b8e_128x256_Bc3UnormBlock.png", spray_prompt),
    ]:
        img, mips = make(dump / name)
        img.transpose(Image.FLIP_TOP_BOTTOM).save(out / f"{key}_preview.png")
        write_dds(img, mips, out / f"{key}_kbm.dds")
        print(key, img.size, mips)


if __name__ == "__main__":
    main()

from __future__ import annotations

import argparse
import random
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def main() -> None:
    parser = argparse.ArgumentParser(description="Create a white, paint-textured Q prompt icon as DXT5 DDS.")
    parser.add_argument("reference_dds", type=Path)
    parser.add_argument("output_dds", type=Path)
    parser.add_argument("preview_png", type=Path)
    parser.add_argument("--encoder-path", type=Path, required=True)
    args = parser.parse_args()

    sys.path.insert(0, str(args.encoder_path.resolve()))
    import ispc_texcomp

    source = args.reference_dds.read_bytes()
    if source[:4] != b"DDS " or source[84:88] != b"DXT5":
        raise SystemExit("Reference must be a DXT5 DDS texture")
    height = int.from_bytes(source[12:16], "little")
    width = int.from_bytes(source[16:20], "little")
    if width != 256 or height != 256:
        raise SystemExit(f"Expected 256x256 prompt texture; got {width}x{height}")

    random.seed(82419)
    mask = Image.new("L", (width, height), 0)
    draw = ImageDraw.Draw(mask)
    draw.ellipse((36, 31, 219, 224), outline=230, width=7)
    font = ImageFont.truetype(Path(r"C:\Windows\Fonts\seguisb.ttf"), 156)
    box = draw.textbbox((0, 0), "Q", font=font, stroke_width=0)
    text_x = (width - (box[2] - box[0])) / 2 - box[0] - 1
    text_y = (height - (box[3] - box[1])) / 2 - box[1] - 7
    draw.text((text_x, text_y), "Q", font=font, fill=255)

    # Add sparse paint wear only along the outer ring so the Q stays legible.
    flecks = ImageDraw.Draw(mask)
    for _ in range(140):
        x, y = random.randrange(width), random.randrange(height)
        radius = random.choice((1, 1, 2))
        # The ring is centered near (128,128), radius ~92. Avoid the letter area.
        distance = ((x - 128) ** 2 + (y - 128) ** 2) ** 0.5
        if 78 <= distance <= 108 and mask.getpixel((x, y)) > 0:
            flecks.ellipse((x - radius, y - radius, x + radius, y + radius), fill=random.randrange(80, 170))

    rgba = Image.new("RGBA", (width, height), (245, 243, 235, 0))
    rgba.putalpha(mask)
    args.preview_png.parent.mkdir(parents=True, exist_ok=True)
    rgba.save(args.preview_png)
    surface = ispc_texcomp.RGBASurface(rgba.tobytes(), width, height, width * 4)
    compressed = ispc_texcomp.compress_blocks_bc3(surface)
    args.output_dds.parent.mkdir(parents=True, exist_ok=True)
    args.output_dds.write_bytes(source[:128] + compressed)


if __name__ == "__main__":
    main()

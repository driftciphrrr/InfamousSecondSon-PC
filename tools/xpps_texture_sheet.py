from __future__ import annotations

import argparse
import csv
import math
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def main() -> None:
    parser = argparse.ArgumentParser(description="Catalog and make contact sheets from extracted XPPS DDS textures.")
    parser.add_argument("texture_dir", type=Path)
    parser.add_argument("output_dir", type=Path)
    parser.add_argument("--columns", type=int, default=12)
    parser.add_argument("--rows", type=int, default=10)
    parser.add_argument("--tile-width", type=int, default=128)
    parser.add_argument("--tile-height", type=int, default=144)
    parser.add_argument("--max-dimension", type=int, default=0, help="Only include textures no larger than this on either axis.")
    parser.add_argument("--min-dimension", type=int, default=0, help="Exclude textures smaller than this on either axis.")
    parser.add_argument("--max-colors", type=int, default=0, help="Only include textures with no more than this many RGBA colors.")
    parser.add_argument("--mode", choices=("L", "RGB", "RGBA"), help="Only include textures decoded in this Pillow mode.")
    args = parser.parse_args()

    args.output_dir.mkdir(parents=True, exist_ok=True)
    records: list[tuple[Path, tuple[int, int], str]] = []
    for path in sorted(args.texture_dir.glob("*.dds")):
        try:
            with Image.open(path) as image:
                records.append((path, image.size, image.mode))
        except Exception as error:
            print(f"Skipping {path.name}: {error}")

    with (args.output_dir / "textures.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        writer.writerow(["index", "filename", "width", "height", "mode", "bytes"])
        for index, (path, (width, height), mode) in enumerate(records):
            writer.writerow([index, path.name, width, height, mode, path.stat().st_size])

    selected = []
    for index, record in enumerate(records):
        _path, (width, height), mode = record
        if args.mode and mode != args.mode:
            continue
        if args.max_dimension and max(width, height) > args.max_dimension:
            continue
        if args.min_dimension and min(width, height) < args.min_dimension:
            continue
        if args.max_colors:
            with Image.open(record[0]) as image:
                colors = image.convert("RGBA").getcolors(maxcolors=args.max_colors + 1)
                if colors is None or len(colors) > args.max_colors:
                    continue
        selected.append((index, record))

    page_size = args.columns * args.rows
    pages = math.ceil(len(selected) / page_size)
    font = ImageFont.load_default()
    for page in range(pages):
        subset = selected[page * page_size : (page + 1) * page_size]
        sheet = Image.new("RGB", (args.columns * args.tile_width, args.rows * args.tile_height), (34, 34, 34))
        draw = ImageDraw.Draw(sheet)
        for offset, (index, (path, (width, height), _mode)) in enumerate(subset):
            col = offset % args.columns
            row = offset // args.columns
            left = col * args.tile_width
            top = row * args.tile_height
            with Image.open(path) as image:
                image = image.convert("RGBA")
                image.thumbnail((args.tile_width - 8, args.tile_height - 36), Image.Resampling.LANCZOS)
                x = left + (args.tile_width - image.width) // 2
                y = top + 2 + (args.tile_height - 36 - image.height) // 2
                background = Image.new("RGBA", image.size, (144, 144, 144, 255))
                background.alpha_composite(image)
                sheet.paste(background.convert("RGB"), (x, y))
            label = f"{index}: {path.stem[:16]}"
            size_label = f"{width}x{height}"
            draw.text((left + 3, top + args.tile_height - 31), label, fill="white", font=font)
            draw.text((left + 3, top + args.tile_height - 16), size_label, fill=(180, 220, 255), font=font)
        output_path = args.output_dir / f"sheet_{page:02d}.png"
        sheet.save(output_path, optimize=True)
        print(output_path)

    print(f"Catalogued {len(records)} DDS textures; selected {len(selected)} in {pages} sheets.")


if __name__ == "__main__":
    main()

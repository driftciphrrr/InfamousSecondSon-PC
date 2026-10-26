from __future__ import annotations

import argparse
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


def main() -> None:
    parser = argparse.ArgumentParser(description="Create the inFAMOUS KBM controls texture used by the XPPS patch.")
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
    if width != 1024 or height != 512:
        raise SystemExit(f"Expected 1024x512 controller diagram; got {width}x{height}")

    canvas = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    draw = ImageDraw.Draw(canvas)
    regular_path = Path(r"C:\Windows\Fonts\segoeui.ttf")
    bold_path = Path(r"C:\Windows\Fonts\seguisb.ttf")
    title_font = ImageFont.truetype(bold_path, 32)
    section_font = ImageFont.truetype(bold_path, 18)
    key_font = ImageFont.truetype(bold_path, 24)
    action_font = ImageFont.truetype(bold_path, 18)
    hint_font = ImageFont.truetype(regular_path, 15)

    white = (241, 239, 231, 255)
    muted = (192, 198, 200, 255)
    red = (211, 43, 44, 255)
    panel = (13, 17, 21, 238)
    key_fill = (31, 36, 41, 255)

    draw.rounded_rectangle((12, 12, 1012, 500), radius=22, fill=panel, outline=(220, 222, 218, 180), width=2)
    draw.rounded_rectangle((12, 12, 1012, 70), radius=22, fill=(20, 23, 27, 255))
    draw.rectangle((12, 52, 1012, 70), fill=(20, 23, 27, 255))
    draw.rectangle((12, 12, 22, 70), fill=red)
    draw.text((42, 24), "KEYBOARD  /  MOUSE", font=title_font, fill=white)
    draw.text((760, 32), "INFAMOUS CONTROLS", font=section_font, fill=muted)
    draw.line((34, 82, 990, 82), fill=(230, 230, 225, 90), width=2)

    # Movement block: a compact, familiar WASD key cluster.
    draw.text((44, 98), "MOVE", font=section_font, fill=red)
    key_boxes = {"W": (115, 126), "A": (58, 202), "S": (115, 202), "D": (172, 202)}
    for label, (x, y) in key_boxes.items():
        draw.rounded_rectangle((x, y, x + 50, y + 54), radius=7, fill=key_fill, outline=(230, 232, 226, 220), width=2)
        box = draw.textbbox((0, 0), label, font=key_font)
        draw.text((x + (50 - (box[2] - box[0])) / 2, y + 8), label, font=key_font, fill=white)
    draw.text((54, 282), "W A S D", font=action_font, fill=white)
    draw.text((54, 308), "Move", font=hint_font, fill=muted)

    # Mouse diagram and primary mouse actions.
    draw.text((264, 98), "MOUSE", font=section_font, fill=red)
    draw.rounded_rectangle((306, 128, 408, 305), radius=46, fill=key_fill, outline=(230, 232, 226, 220), width=3)
    draw.line((357, 132, 357, 212), fill=(230, 232, 226, 210), width=2)
    draw.line((306, 215, 408, 215), fill=(230, 232, 226, 160), width=2)
    draw.rounded_rectangle((348, 151, 366, 190), radius=8, fill=(85, 91, 96, 255), outline=muted, width=1)
    draw.text((272, 326), "Move mouse  Look", font=hint_font, fill=white)
    draw.text((272, 354), "Left click     Shoot", font=hint_font, fill=muted)
    draw.text((272, 380), "Right click   Aim", font=hint_font, fill=muted)

    # Keycaps and labels for the game's core actions.
    draw.text((470, 98), "ACTIONS", font=section_font, fill=red)
    actions = [
        ("SPACE", "Jump / hover"),
        ("E", "Dash"),
        ("F", "Melee / Comet Drop"),
        ("Q", "Drain / absorb power"),
        ("L SHIFT", "Heavy ammo (R1)"),
        ("L CTRL", "Special power (L1)"),
        ("G", "Good Karma prompt"),
        ("C", "L3"),
        ("SIDE MOUSE", "R3"),
        ("ARROWS", "D-pad / menus"),
        ("ESC", "Options / menus"),
    ]
    row_y = 126
    for index, (key, label) in enumerate(actions):
        col = index // 6
        row = index % 6
        x = 470 + col * 263
        y = row_y + row * 57
        key_w = 94 if len(key) < 7 else 128
        draw.rounded_rectangle((x, y, x + key_w, y + 40), radius=7, fill=key_fill, outline=(220, 222, 218, 210), width=2)
        box = draw.textbbox((0, 0), key, font=action_font)
        text_x = x + (key_w - (box[2] - box[0])) / 2
        draw.text((text_x, y + 10), key, font=action_font, fill=white)
        label_x = x + key_w + 12
        draw.text((label_x, y + 10), label, font=hint_font, fill=white)

    draw.line((34, 466, 990, 466), fill=(230, 230, 225, 90), width=1)
    draw.text((44, 474), "F7  Toggle mouse capture     F1  Show / hide this guide", font=hint_font, fill=muted)

    args.preview_png.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(args.preview_png)
    surface = ispc_texcomp.RGBASurface(canvas.tobytes(), width, height, width * 4)
    compressed = ispc_texcomp.compress_blocks_bc3(surface)
    args.output_dds.parent.mkdir(parents=True, exist_ok=True)
    args.output_dds.write_bytes(source[:128] + compressed)


if __name__ == "__main__":
    main()

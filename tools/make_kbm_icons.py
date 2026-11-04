#!/usr/bin/env python3
"""Draws this app's own keyboard / mouse prompt icons for app/resources/tex_replace.

Style: solid white keycaps with the label cut out (the game's PS glyphs are flat white shapes
with the symbol cut out, which its UI tints and fades), Bahnschrift labels, drawn mice with the
pressed button filled. Pictures are upright; tex_replace flips them into the upside-down atlas.

usage: py -I make_kbm_icons.py <out dir>
"""

from __future__ import annotations

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

SCALE = 4  # drawn large, then downsampled for clean edges
FONT = "C:/Windows/Fonts/bahnschrift.ttf"


def font(px: int, weight: str = "Bold") -> ImageFont.FreeTypeFont:
    f = ImageFont.truetype(FONT, px * SCALE)
    try:
        f.set_variation_by_name(weight)
    except Exception:
        pass
    return f


def canvas(w: int, h: int) -> tuple[Image.Image, ImageDraw.ImageDraw]:
    im = Image.new("L", (w * SCALE, h * SCALE), 0)
    return im, ImageDraw.Draw(im)


def finish(im: Image.Image, w: int, h: int) -> Image.Image:
    alpha = im.resize((w, h), Image.LANCZOS)
    out = Image.new("RGBA", (w, h), (255, 255, 255, 0))
    out.putalpha(alpha)
    return out


def fit_text(d: ImageDraw.ImageDraw, text: str, box: tuple[int, int, int, int], px: int) -> None:
    """Cuts text out (alpha 0), centred in box, shrunk to fit."""
    x0, y0, x1, y1 = box
    while px > 6:
        f = font(px, "Bold" if len(text) <= 2 else "SemiBold Condensed")
        l, t, r, b = d.textbbox((0, 0), text, font=f)
        if r - l <= x1 - x0 and b - t <= y1 - y0:
            break
        px -= 1
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    d.text((cx - (l + r) / 2, cy - (t + b) / 2), text, font=f, fill=0)


def keycap(w: int, h: int, label: str, pad: int = 3) -> Image.Image:
    im, d = canvas(w, h)
    s = SCALE
    x0, y0, x1, y1 = pad * s, pad * s, (w - pad) * s - 1, (h - pad) * s - 1
    r = min(w, h) * s // 5
    d.rounded_rectangle((x0, y0, x1, y1), r, fill=255)
    # A thin inner ring: the key's top face.
    ring = 2 * s
    d.rounded_rectangle((x0 + ring * 2, y0 + ring * 2, x1 - ring * 2, y1 - ring * 3), r - ring,
                        outline=0, width=max(1, s // 2))
    inner = (x0 + ring * 3, y0 + ring * 2, x1 - ring * 3, y1 - ring * 3)
    size = int((y1 - y0) / s * (0.62 if len(label) <= 1 else 0.5))
    fit_text(d, label, inner, size)
    return finish(im, w, h)


def mouse(w: int, h: int, button: str) -> Image.Image:
    """button: left / right / middle / move."""
    im, d = canvas(w, h)
    s = SCALE
    mh = (h - 6) * s
    mw = int(mh * 0.66)
    x0 = (w * s - mw) // 2
    y0 = 3 * s
    x1, y1 = x0 + mw, y0 + mh
    line = 3 * s
    d.rounded_rectangle((x0, y0, x1, y1), mw // 2, fill=255)
    d.rounded_rectangle((x0 + line, y0 + line, x1 - line, y1 - line), mw // 2 - line, fill=0)
    split = y0 + int(mh * 0.42)
    mid = (x0 + x1) // 2
    d.line((x0, split, x1, split), fill=255, width=line)
    d.line((mid, y0, mid, split), fill=255, width=line)
    if button == "left":
        d.pieslice((x0, y0, x1, y0 + mw), 180, 270, fill=255)
        d.rectangle((x0 + line, y0 + mw // 2, mid, split), fill=255)
    elif button == "right":
        d.pieslice((x0, y0, x1, y0 + mw), 270, 360, fill=255)
        d.rectangle((mid, y0 + mw // 2, x1 - line, split), fill=255)
    elif button == "middle":
        wheel = mw // 7
        d.rounded_rectangle((mid - wheel, y0 + int(mh * 0.1), mid + wheel, split - line),
                            wheel, fill=255)
    elif button == "move":
        # Arrows out of the mouse's sides.
        a = 5 * s
        cy = (y0 + y1) // 2 + 2 * s
        for sx in (-1, 1):
            tip = mid + sx * (mw // 2 + 8 * s)
            base = mid + sx * (mw // 2 + 2 * s)
            d.polygon([(tip, cy), (base, cy - a), (base, cy + a)], fill=255)
    return finish(im, w, h)


def wasd(w: int, h: int) -> Image.Image:
    im, d = canvas(w, h)
    s = SCALE
    k = (min(w // 3, h // 2) - 1) * s
    gap = s
    total_w = 3 * k + 2 * gap
    x0 = (w * s - total_w) // 2
    y0 = (h * s - (2 * k + gap)) // 2
    keys = [("W", x0 + k + gap, y0), ("A", x0, y0 + k + gap), ("S", x0 + k + gap, y0 + k + gap),
            ("D", x0 + 2 * (k + gap), y0 + k + gap)]
    for label, x, y in keys:
        d.rounded_rectangle((x, y, x + k, y + k), k // 4, fill=255)
        fit_text(d, label, (x + s, y + s, x + k - s, y + k - s), int(k / s * 0.7))
    return finish(im, w, h)


def numpad(w: int, h: int, active: str | None) -> Image.Image:
    """The four numpad arrow keys in a plus; active = 8/4/6/2 is the filled one, None = all."""
    im, d = canvas(w, h)
    s = SCALE
    k = (min(w, h) // 3) * s
    cx, cy = w * s // 2, h * s // 2
    pos = {"8": (cx - k // 2, cy - k - k // 2), "2": (cx - k // 2, cy + k // 2),
           "4": (cx - k - k // 2, cy - k // 2), "6": (cx + k // 2, cy - k // 2)}
    for label, (x, y) in pos.items():
        box = (x + s // 2, y + s // 2, x + k - s // 2, y + k - s // 2)
        if active is None or active == label:
            d.rounded_rectangle(box, k // 4, fill=255)
            fit_text(d, label, (box[0] + s, box[1] + s, box[2] - s, box[3] - s), int(k / s * 0.75))
        else:
            d.rounded_rectangle(box, k // 4, outline=255, width=max(2, s))
    return finish(im, w, h)


ICONS = {
    # file: (w, h, maker)
    "cross.png": (50, 50, lambda w, h: keycap(w, h, "Space")),
    "circle.png": (50, 50, lambda w, h: keycap(w, h, "E")),
    "square.png": (50, 50, lambda w, h: mouse(w, h, "left")),
    "triangle.png": (50, 50, lambda w, h: keycap(w, h, "G")),
    "l1.png": (58, 50, lambda w, h: mouse(w, h, "middle")),
    "r1.png": (58, 50, lambda w, h: keycap(w, h, "Shift")),
    "l2.png": (58, 50, lambda w, h: mouse(w, h, "right")),
    "r2.png": (58, 50, lambda w, h: mouse(w, h, "left")),
    "l3.png": (58, 50, lambda w, h: keycap(w, h, "C")),
    "r3.png": (58, 50, lambda w, h: keycap(w, h, "V")),
    "left_stick.png": (58, 50, wasd),
    "right_stick.png": (58, 50, lambda w, h: mouse(w, h, "move")),
    "options.png": (58, 50, lambda w, h: keycap(w, h, "Esc")),
    "options_b.png": (58, 50, lambda w, h: keycap(w, h, "Esc")),
    "start.png": (60, 42, lambda w, h: keycap(w, h, "Esc")),
    # Keys, not a plus: the plus of four arrow keys read as the D-pad still (user, 11-04).
    "dpad.png": (50, 50, lambda w, h: keycap(w, h, "Num")),
    "dpad_up.png": (50, 50, lambda w, h: keycap(w, h, "Nm8")),
    "dpad_down.png": (50, 50, lambda w, h: keycap(w, h, "Nm2")),
    "dpad_left.png": (50, 50, lambda w, h: keycap(w, h, "Nm4")),
    "dpad_right.png": (50, 50, lambda w, h: keycap(w, h, "Nm6")),
    "big_l.png": (50, 50, lambda w, h: mouse(w, h, "middle")),
    "big_r.png": (50, 50, lambda w, h: keycap(w, h, "Shift")),
    "big_l2.png": (50, 50, lambda w, h: mouse(w, h, "right")),
    "big_r2.png": (50, 50, lambda w, h: mouse(w, h, "left")),
    "big_l3.png": (50, 50, lambda w, h: keycap(w, h, "C")),
    "big_r3.png": (50, 50, lambda w, h: keycap(w, h, "V")),
    "touchpad.png": (52, 36, lambda w, h: keycap(w, h, "Q", pad=1)),
}


def main() -> None:
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    for name, (w, h, make) in ICONS.items():
        make(w, h).save(out / name)
    print(f"{len(ICONS)} icons in {out}")


if __name__ == "__main__":
    main()

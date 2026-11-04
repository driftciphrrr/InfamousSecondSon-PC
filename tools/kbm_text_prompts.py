#!/usr/bin/env python3
"""Rewrites inFAMOUS Second Son's button prompts as keyboard/mouse keys.

The game's text (art/cache/lang_<language>_text*.xpps) writes button prompts as private-use
characters, "Press \\uF083 to jump", which its font draws as PS4 buttons. Each is three bytes of
UTF-8, so it is swapped for a three-letter key label of the KBM preset ("Press Spc to jump"):
every string keeps its length and the archive its layout. Only characters inside valid UTF-8
text runs are touched. The original archive is read, never written.

usage: kbm_text_prompts.py <game folder> <patch folder> [language ...]
       (default language: english; writes <patch folder>/art/cache/lang_<language>_text*.xpps)
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

# Glyph -> label, following the CUSA00004 KBM preset (input_config/CUSA00004.ini).
LABELS = {
    0xF080: "[E]",  # Circle: dash, smoke dash
    0xF081: "LMB",  # Square: melee, takedown, comet drop (left click; Ctrl climbs down)
    0xF082: "[G]",  # Triangle: subdue, options and saves
    0xF083: "Spc",  # Cross: jump, hover
    0xF084: "MMB",  # L1: bomb, stasis, invisible (middle mouse button)
    0xF085: "RMB",  # L2: aim / zoom
    0xF086: "Sft",  # R1: heavy (barrage, missile, beam)
    0xF087: "LMB",  # R2: shoot
    0xF089: "[Q]",  # Touchpad: power upgrades (Q and B both press it; the icons show Q)
    0xF08A: "WSD",  # Left stick: move
    0xF08B: "[C]",  # L3: photo mode start and exit
    0xF08C: "Mse",  # Right stick: look
    0xF08D: "[V]",  # R3: photo mode reset
    0xF08E: "Spc",  # Cross in menus: confirm
    0xF08F: "[E]",  # Circle in menus: back
    0xF091: "Nm6",  # D-pad right (u_btn_dpad_right)
    0xF092: "Nm8",  # D-pad up (u_btn_dpad_up): phone -> numpad 8
    0xF093: "Nm4",  # D-pad left (u_btn_dpad_left)
    0xF094: "C+V",  # L3 + R3: karma bomb (C is L3, V a second R3 key)
    0xF09B: "RMB",  # Zoom
}

# A PS4 button that does several things gets the key of the thing a string is about.
CONTEXT_LABELS = {
    0xF081: [("drop down", "Ctl"), ("climb down", "Ctl")],
}

# A glyph that is the whole string: u_btn_dpad_down is U+F094, as the karma bomb is in sentences.
ALONE_LABELS = {0xF094: "Nm2"}

# Whole strings about holding the controller. Delete turns graffiti aim on and, held, shakes; the
# mouse aims the can; left click sprays (src/sdl_window.cpp, src/input/input_mouse.cpp).
KBM_STRINGS = {
    "Use a one-handed vertical grip on your wireless controller":
        "Press Delete to hold the can, then aim it with the mouse",
    "Hold out your spray-paint can": "Press Delete to hold your can",
    "Shake": "[Del]",
    "Rattle Spraypaint Can": "Hold Delete to Rattle",
    "Rattle Spray Can": "Hold Delete Key",
    "Rattle Controller": "Hold Del to Shake",
    "Hold Sideways": "Press Delete",
    "Hold Spray Can Sideways": "Press Delete, Aim Mouse",
    "Hold Wireless Controller Sideways": "Press Delete, Then Aim With Mouse",
}

# Sticks and buttons named in words next to the glyph's label (these run after the labels).
KBM_PHRASES = [
    ("pull back on the Left Stick WSD", "hold S"),
    ("the Left Stick WSD", "W A S D"),
    ("Left Stick WSD", "W A S D"),
    ("Right Stick Mse", "the mouse"),
    ("press L3 button", "press C"),
]

# Prompts that name the touchpad in words. Whole strings shown centered on screen are reworded to
# their exact length; elsewhere the phrase is swapped and the string ends in spaces, which don't
# show, so it keeps its length.
WHOLE_STRINGS = {
    "Press and Hold the Touch Pad Button with both thumbs":
        "Press and Hold Q to push the car off with both hands",
    "Press and Hold the Touch Pad Button to move the car":
        "Press and Hold Q to lift the car and move it aside.",
    "Swipe the Touch Pad to open the door":
        "Press the arrow key to open the door",
    "Press Touch Pad Button for Details":
        "Press Q to see more of the Details",
}
PHRASES = [
    ("the Touch Pad Button with both thumbs", "Q"),
    ("the Touch Pad Button", "Q"),
    ("Touch Pad Button", "Q"),
    ("Swipe the Touch Pad", "Press an arrow key"),
]

TEXT_RUN = re.compile(rb"[\x09\x0a\x0d\x20-\x7e\x80-\xff]{3,}")


def patch(data: bytes) -> tuple[bytes, dict[int, int]]:
    out = bytearray(data)
    counts: dict[int, int] = {}
    for run in TEXT_RUN.finditer(data):
        try:
            text = run.group().decode("utf-8")
        except UnicodeDecodeError:
            continue
        if not any(ord(c) in LABELS for c in text):
            continue
        pos = run.start()
        for ch in text:
            size = len(ch.encode("utf-8"))
            label = LABELS.get(ord(ch))
            if text == ch:
                label = ALONE_LABELS.get(ord(ch), label)
            for phrase, context_label in CONTEXT_LABELS.get(ord(ch), []):
                if phrase in text.lower():
                    label = context_label
            if label is not None:
                assert size == 3 and len(label) == 3
                out[pos:pos + 3] = label.encode("ascii")
                counts[ord(ch)] = counts.get(ord(ch), 0) + 1
            pos += size
    rewritten = rewrite_touchpad_text(out)
    if rewritten:
        counts[0] = rewritten
    return bytes(out), counts


def rewrite_touchpad_text(out: bytearray) -> int:
    """Swaps the touchpad named in words for its key, in place. Returns the strings changed."""
    changed = 0
    for run in TEXT_RUN.finditer(bytes(out)):
        try:
            text = run.group().decode("utf-8")
        except UnicodeDecodeError:
            continue
        new = KBM_STRINGS.get(text, text)
        if "Touch Pad" in new:
            for old, replacement in WHOLE_STRINGS.items():
                assert len(old) == len(replacement), (old, replacement)
                new = new.replace(old, replacement)
            for old, replacement in PHRASES:
                new = new.replace(old, replacement)
        for old, replacement in KBM_PHRASES:
            new = new.replace(old, replacement)
        if new == text:
            continue
        size = len(run.group())
        encoded = new.encode("utf-8")
        assert len(encoded) <= size, new
        out[run.start():run.end()] = encoded + b" " * (size - len(encoded))
        changed += 1
    return changed


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    game, patch_dir = Path(sys.argv[1]), Path(sys.argv[2])
    languages = sys.argv[3:] or ["english"]
    out_dir = patch_dir / "art" / "cache"
    out_dir.mkdir(parents=True, exist_ok=True)
    for language in languages:
        for source in sorted((game / "art" / "cache").glob(f"lang_{language}_text*.xpps")):
            data = source.read_bytes()
            patched, counts = patch(data)
            assert len(patched) == len(data)
            (out_dir / source.name).write_bytes(patched)
            total = sum(counts.values())
            detail = ", ".join(f"U+{c:04X} x{n}" if c else f"touchpad in words x{n}"
                               for c, n in sorted(counts.items()))
            print(f"{source.name}: {total} prompts ({detail})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

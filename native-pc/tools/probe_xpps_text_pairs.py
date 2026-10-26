#!/usr/bin/env python3
"""Find likely adjacent localized-text/key string pairs in an .xpps file.

This heuristic is for format research only. It does not claim that the
resource's binary records have been decoded and it writes no extracted data.
"""

from __future__ import annotations

import argparse
import re
from collections import Counter
from pathlib import Path


KEY = re.compile(r"[a-z][a-z0-9_]{3,}\Z")


def printable_utf8(value: bytes) -> str | None:
    try:
        text = value.decode("utf-8")
    except UnicodeDecodeError:
        return None
    return text if text and text.isprintable() else None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resource", type=Path)
    parser.add_argument("--from-offset", type=lambda value: int(value, 0), default=0)
    parser.add_argument("--show", type=int, default=25)
    parser.add_argument("--show-gaps", action="store_true", help="show bytes between adjacent candidate pairs")
    parser.add_argument("--gaps-summary", action="store_true", help="summarize repeated candidate gap lengths and byte patterns")
    args = parser.parse_args()

    path = args.resource.expanduser().resolve()
    if path.suffix.lower() != ".xpps" or not path.is_file():
        parser.error("provide an existing .xpps file")
    data = path.read_bytes()
    if not 0 <= args.from_offset < len(data) or args.show < 0:
        parser.error("invalid offset or display count")

    fields: list[tuple[int, str]] = []
    pos = args.from_offset
    while pos < len(data):
        end = data.find(b"\0", pos)
        if end < 0:
            break
        text = printable_utf8(data[pos:end])
        if text:
            fields.append((pos, text))
        pos = end + 1

    pairs: list[tuple[int, str, int, str]] = []
    for previous, following in zip(fields, fields[1:]):
        text_offset, text = previous
        key_offset, key = following
        has_text_punctuation = any(mark in text for mark in "!?.,'\"")
        if (" " in text or has_text_punctuation) and KEY.fullmatch(key) and "_" in key:
            pairs.append((text_offset, text, key_offset, key))

    print(f"Resource: {path.name} ({len(data):,} bytes)")
    print(f"Printable UTF-8 NUL fields: {len(fields):,}")
    print(f"Likely text-to-key adjacencies: {len(pairs):,}")
    for index, (text_offset, text, key_offset, key) in enumerate(pairs[: args.show]):
        escaped_text = text[:160].encode("ascii", errors="backslashreplace").decode("ascii")
        print(f"{text_offset:#010x} {escaped_text!r}")
        print(f"{key_offset:#010x} {key}")
        if args.show_gaps and index + 1 < len(pairs):
            key_end = data.find(b"\0", key_offset)
            next_text_offset = pairs[index + 1][0]
            gap = data[key_end + 1 : next_text_offset] if key_end >= 0 else b""
            if len(gap) <= 64:
                print(f"  next-record candidate gap ({len(gap)} bytes): {gap.hex(' ')}")
    if args.gaps_summary:
        all_gaps: list[bytes] = []
        for current, following in zip(pairs, pairs[1:]):
            key_end = data.find(b"\0", current[2])
            gap = data[key_end + 1 : following[0]] if key_end >= 0 else b""
            if 0 < len(gap) <= 64:
                all_gaps.append(gap)
        print("Candidate gap lengths:", dict(sorted(Counter(map(len, all_gaps)).items())))
        print("Most frequent exact gaps:")
        for gap, count in Counter(all_gaps).most_common(10):
            print(f"  {count:4d} x {len(gap):2d} bytes: {gap.hex(' ')}")
    print("Adjacency is a heuristic; binary record semantics remain undecoded.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

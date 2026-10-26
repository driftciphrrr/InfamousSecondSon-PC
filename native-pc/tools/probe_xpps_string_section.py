#!/usr/bin/env python3
"""Inspect a suspected NUL-terminated ASCII table in a local .xpps file.

This is a bounded, read-only format probe. It does not extract or alter assets.
"""

from __future__ import annotations

import argparse
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resource", type=Path)
    parser.add_argument("--offset", type=lambda value: int(value, 0), required=True)
    parser.add_argument("--max-strings", type=int, default=30)
    parser.add_argument("--max-zero-padding", type=int, default=16)
    args = parser.parse_args()

    path = args.resource.expanduser().resolve()
    if path.suffix.lower() != ".xpps" or not path.is_file():
        parser.error("provide an existing .xpps file")
    if args.offset < 0 or args.offset >= path.stat().st_size:
        parser.error("--offset must be inside the resource")
    if args.max_strings < 1:
        parser.error("--max-strings must be positive")
    if args.max_zero_padding < 0:
        parser.error("--max-zero-padding cannot be negative")

    data = path.read_bytes()
    pos = args.offset
    total = 0
    shown = 0
    first_bad: tuple[int, bytes] | None = None
    lengths: list[int] = []
    skipped_padding = 0
    while pos < len(data):
        end = data.find(b"\0", pos)
        if end < 0:
            first_bad = (pos, data[pos : pos + 32])
            break
        value = data[pos:end]
        if not value:
            next_pos = pos
            while next_pos < len(data) and data[next_pos] == 0:
                next_pos += 1
            padding = next_pos - pos
            next_end = data.find(b"\0", next_pos)
            next_value = data[next_pos:next_end] if next_end >= 0 else b""
            if (
                padding <= args.max_zero_padding
                and next_value
                and all(0x20 <= byte <= 0x7E for byte in next_value)
            ):
                skipped_padding += padding
                pos = next_pos
                continue
            first_bad = (pos, data[pos : pos + 32])
            break
        if any(byte < 0x20 or byte > 0x7E for byte in value):
            first_bad = (pos, value[:32])
            break
        total += 1
        lengths.append(len(value))
        if shown < args.max_strings:
            print(f"{pos:#010x}  {value[:200].decode('ascii')}")
            shown += 1
        pos = end + 1

    print(f"Resource: {path.name} ({len(data):,} bytes)")
    print(f"ASCII NUL-terminated entries from {args.offset:#x}: {total:,}")
    if lengths:
        print(f"String lengths: min={min(lengths)}, max={max(lengths)}, mean={sum(lengths) / len(lengths):.1f}")
    print(f"Short zero-padding bytes skipped: {skipped_padding:,}")
    print(f"Candidate string-run end: {pos:#x}")
    if first_bad:
        at, sample = first_bad
        print(f"First non-string at {at:#x}: {sample.hex(' ')}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

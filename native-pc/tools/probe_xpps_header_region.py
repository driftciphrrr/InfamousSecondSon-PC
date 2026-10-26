#!/usr/bin/env python3
"""Print a small raw .xpps header region and aligned little-endian words."""

from __future__ import annotations

import argparse
import struct
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", nargs="+", type=Path)
    parser.add_argument("--start", type=lambda value: int(value, 0), default=0x80)
    parser.add_argument("--length", type=lambda value: int(value, 0), default=0x100)
    args = parser.parse_args()
    if args.start < 0 or not 1 <= args.length <= 0x1000:
        parser.error("--start must be nonnegative and --length must be 1..4096")

    for path_arg in args.resources:
        path = path_arg.expanduser().resolve()
        if not path.is_file() or path.suffix.lower() != ".xpps":
            parser.error(f"expected an existing .xpps file: {path}")
        with path.open("rb") as stream:
            header = stream.read(0xB4)
            stream.seek(args.start)
            data = stream.read(args.length)
        print(f"{path.name}: size={path.stat().st_size:,}, region=0x{args.start:x}..0x{args.start + len(data):x}")
        if len(header) >= 0xB4:
            offsets = (0x18, 0x1C, 0x20, 0x98, 0x9C, 0xA0, 0xB0)
            words = ", ".join(
                f"u32@0x{offset:x}={struct.unpack_from('<I', header, offset)[0]}"
                for offset in offsets
            )
            print(f"  raw header words: {words}")
            print(f"  candidate bytes@0x78: {header[0x78:0x88].hex()}")
        for offset in range(0, len(data), 16):
            row = data[offset:offset + 16]
            absolute = args.start + offset
            words = []
            for word_offset in range(0, len(row) - 3, 4):
                words.append(f"{struct.unpack_from('<I', row, word_offset)[0]:08x}")
            print(f"  0x{absolute:08x}: {row.hex(' '):47} | {' '.join(words)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

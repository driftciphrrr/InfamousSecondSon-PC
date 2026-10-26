#!/usr/bin/env python3
"""Find low-valued 16-bit runs in one candidate KCAP range (heuristic only)."""

from __future__ import annotations

import argparse
import struct
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", nargs="+", type=Path)
    parser.add_argument("--row", type=int, default=10,
                        help="candidate 12-byte row index (default: 10)")
    parser.add_argument("--max-value", type=int, default=32,
                        help="largest u16 value to include in a run")
    parser.add_argument("--min-values", type=int, default=12,
                        help="minimum consecutive u16 values in a run")
    parser.add_argument("--min-unique", type=int, default=6,
                        help="minimum distinct values in a run")
    parser.add_argument("--max-bytes", type=int, default=16 * 1024 * 1024,
                        help="maximum candidate-range bytes read per resource")
    args = parser.parse_args()
    if args.row < 0 or not 0 <= args.max_value <= 0xFFFF:
        parser.error("row must be nonnegative and max-value must fit u16")
    if args.min_values < 3 or args.min_unique < 2 or args.max_bytes < 2:
        parser.error("min-values, min-unique, and max-bytes are too small")

    for path_arg in args.resources:
        path = path_arg.expanduser().resolve()
        if not path.is_file() or path.suffix.lower() != ".xpps":
            parser.error(f"expected an existing .xpps file: {path}")
        file_size = path.stat().st_size
        with path.open("rb") as stream:
            header = stream.read(0xB4)
            if len(header) < 0xB4 or header[:4] != b"KCAP":
                print(f"{path.name}: skipped (short or not KCAP)")
                continue
            family = struct.unpack_from("<H", header, 6)[0]
            table_offset = struct.unpack_from("<I", header, 0x1C)[0]
            row_count = struct.unpack_from("<I", header, 0xB0)[0]
            table_end = table_offset + row_count * 12
            if table_end > file_size or args.row >= row_count:
                print(f"{path.name}: candidate table or requested row is out of bounds")
                continue
            stream.seek(table_offset + args.row * 12)
            kind, length, offset = struct.unpack("<III", stream.read(12))
            if (offset < table_end or offset % 16 or length == 0 or
                    offset + length > file_size):
                print(f"{path.name}: row {args.row} does not meet the block-like bounds filter")
                continue
            if length > args.max_bytes:
                print(f"{path.name}: row {args.row} is {length:,} bytes; over --max-bytes, skipped")
                continue
            stream.seek(offset)
            data = stream.read(length)

        print(f"\n{path.name}: family={family}, row={args.row}, word0=0x{kind:08x}, "
              f"candidate range=0x{offset:x}..0x{offset + length:x} ({length:,} bytes)")
        words = struct.unpack("<" + "H" * (len(data) // 2), data[:len(data) // 2 * 2])
        runs: list[tuple[int, tuple[int, ...]]] = []
        start: int | None = None
        for index, value in enumerate(words):
            if value <= args.max_value and start is None:
                start = index
            elif value > args.max_value and start is not None:
                run = words[start:index]
                if len(run) >= args.min_values and len(set(run)) >= args.min_unique:
                    runs.append((start, run))
                start = None
        if start is not None:
            run = words[start:]
            if len(run) >= args.min_values and len(set(run)) >= args.min_unique:
                runs.append((start, run))
        print(f"Low-u16 candidate runs: {len(runs)} (thresholds are heuristics, not an index-buffer decoder)")
        for word_offset, run in runs:
            shown = ", ".join(str(value) for value in run[:48])
            if len(run) > 48:
                shown += ", ..."
            print(f"  +0x{word_offset * 2:x} count={len(run)} max={max(run)} "
                  f"distinct={len(set(run))}: [{shown}]")
    print("Runs are candidate patterns only; no fields are assigned meanings and nothing is written.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Rank bounded row-10 low-u16 runs across local family-8 KCAP resources.

This is a discovery heuristic, not a mesh decoder. It reads one candidate row
at a time, never extracts payloads, and prints only run metadata and indices.
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path


def inspect(path: Path, row_index: int, max_value: int, min_values: int,
            max_row_bytes: int) -> list[tuple[tuple[int, int, int], str]]:
    size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(0xB4)
        if len(header) < 0xB4 or header[:4] != b"KCAP":
            return []
        family = struct.unpack_from("<H", header, 6)[0]
        if family != 8:
            return []
        table_offset = struct.unpack_from("<I", header, 0x1C)[0]
        row_count = struct.unpack_from("<I", header, 0xB0)[0]
        table_end = table_offset + row_count * 12
        if table_end > size or row_index >= row_count:
            return []
        stream.seek(table_offset + row_index * 12)
        kind, length, offset = struct.unpack("<III", stream.read(12))
        if (offset < table_end or offset % 16 or not length or
                offset + length > size or length > max_row_bytes):
            return []
        stream.seek(offset)
        raw = stream.read(length)
    values = struct.unpack("<" + "H" * (len(raw) // 2), raw[:len(raw) // 2 * 2])
    found: list[tuple[tuple[int, int, int], str]] = []
    start: int | None = None
    for position in range(len(values) + 1):
        low = position < len(values) and values[position] <= max_value
        if low and start is None:
            start = position
        elif not low and start is not None:
            run = values[start:position]
            distinct = len(set(run))
            if len(run) >= min_values and distinct >= 6 and len(run) % 3 == 0:
                # Rank longer, denser runs, but keep the raw features visible;
                # ranking is only a way to prioritize manual inspection.
                score = (len(run), distinct, -max(run))
                details = (f"{path.name} row={row_index} word0=0x{kind:08x} "
                           f"row+0x{offset:x}/0x{length:x} run+0x{start * 2:x} "
                           f"u16={len(run)} max={max(run)} unique={distinct} "
                           f"prefix={list(run[:24])}")
                found.append((score, details))
            start = None
    return found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="local game cache directory")
    parser.add_argument("--row", type=int, default=10)
    parser.add_argument("--max-value", type=int, default=255)
    parser.add_argument("--min-values", type=int, default=24)
    parser.add_argument("--max-row-bytes", type=int, default=16 * 1024 * 1024)
    parser.add_argument("--limit", type=int, default=30,
                        help="maximum candidate runs to print")
    args = parser.parse_args()
    root = args.root.expanduser().resolve()
    if not root.is_dir():
        parser.error("root must be an existing local directory")
    if args.row < 0 or not 0 <= args.max_value <= 0xFFFF:
        parser.error("row or max-value is out of range")
    if args.min_values < 12 or args.max_row_bytes < 2 or args.limit < 1:
        parser.error("min-values, max-row-bytes, and limit must be positive")
    resources = sorted(root.rglob("*.xpps"))
    ranked: list[tuple[tuple[int, int, int], str]] = []
    family8_count = 0
    for path in resources:
        try:
            candidates = inspect(path, args.row, args.max_value,
                                 args.min_values, args.max_row_bytes)
        except (OSError, struct.error):
            continue
        if candidates:
            family8_count += 1
            ranked.extend(candidates)
    ranked.sort(key=lambda item: item[0], reverse=True)
    print(f"Scanned {len(resources)} .xpps files; {family8_count} had qualifying "
          f"family-8 row-{args.row} runs.")
    print("Top heuristic candidates (inspect manually; not confirmed meshes):")
    for _, details in ranked[:args.limit]:
        print("  " + details)
    print("Read-only scan; no assets were extracted or modified.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

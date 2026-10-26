#!/usr/bin/env python3
"""Score simple integer-array hypotheses for a suspected text index region.

The probe never writes or extracts data. Candidate offsets are hypotheses,
not format claims; a high score still needs cross-file validation.
"""

from __future__ import annotations

import argparse
from pathlib import Path


def utf8_c_string_starts(data: bytes) -> set[int]:
    """Find plausible printable UTF-8 NUL strings anywhere in the resource."""
    starts: set[int] = set()
    pos = 0
    while pos < len(data):
        end = data.find(b"\0", pos)
        if end < 0:
            break
        if end > pos:
            try:
                value = data[pos:end].decode("utf-8")
            except UnicodeDecodeError:
                value = ""
            if value and value.isprintable():
                starts.add(pos)
        pos = end + 1
    return starts


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resource", type=Path)
    parser.add_argument("--index-start", type=lambda value: int(value, 0), required=True)
    parser.add_argument("--text-start", type=lambda value: int(value, 0), required=True)
    parser.add_argument("--index-end", type=lambda value: int(value, 0))
    args = parser.parse_args()

    path = args.resource.expanduser().resolve()
    if path.suffix.lower() != ".xpps" or not path.is_file():
        parser.error("provide an existing .xpps file")
    data = path.read_bytes()
    end = args.index_end if args.index_end is not None else args.text_start
    if not (0 <= args.index_start < end <= args.text_start <= len(data)):
        parser.error("require index-start < index-end <= text-start <= file size")

    string_starts = utf8_c_string_starts(data)
    local_string_starts = {value for value in string_starts if value >= args.text_start}
    region = data[args.index_start:end]
    print(f"Resource: {path.name} ({len(data):,} bytes)")
    print(f"Candidate index region: [{args.index_start:#x}, {end:#x}) ({len(region)} bytes)")
    print(f"Plausible printable UTF-8 C strings from {args.text_start:#x} onward: {len(local_string_starts)}")
    if not local_string_starts:
        print("No printable UTF-8 C strings found after the proposed text start.")
        return 0

    targets = {
        "absolute file offsets": local_string_starts,
        "relative to proposed text start": {value - args.text_start for value in local_string_starts},
    }
    candidates: list[tuple[int, str, int, int, int, int]] = []
    for width in (2, 3, 4):
        for endian in ("little", "big"):
            for alignment in range(width):
                values = [
                    int.from_bytes(region[pos : pos + width], endian)
                    for pos in range(alignment, len(region) - width + 1, width)
                ]
                for target_name, target_set in targets.items():
                    matches = sum(value in target_set for value in values)
                    candidates.append((matches, target_name, width, alignment, len(values), 0 if endian == "little" else 1))

    candidates.sort(key=lambda item: (item[0], item[4]), reverse=True)
    for matches, target_name, width, alignment, count, endian_index in candidates[:12]:
        endian = "big" if endian_index else "little"
        print(f"{width}-byte {endian}, alignment {alignment}, {target_name}: {matches}/{count} exact hits")
    best = candidates[0]
    _, target_name, width, alignment, _, endian_index = best
    endian = "big" if endian_index else "little"
    target_set = targets[target_name]
    for pos in range(alignment, len(region) - width + 1, width):
        value = int.from_bytes(region[pos : pos + width], endian)
        if value not in target_set:
            continue
        absolute = value if target_name == "absolute file offsets" else args.text_start + value
        end = data.find(b"\0", absolute)
        sample = data[absolute : end if end >= 0 else absolute + 60]
        print(f"  candidate hit index+{pos:#x} -> file {absolute:#x}: {sample[:80]!r}")
    print("An exact hit is only a numerical coincidence until the same mapping is validated across records and languages.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

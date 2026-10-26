#!/usr/bin/env python3
"""Map raw aligned little-endian words in KCAP prefix windows; no decoding."""

from __future__ import annotations

import argparse
import struct
from collections import Counter, defaultdict
from pathlib import Path

WINDOW_SIZE = 0xB4


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="+", type=Path,
                        help="one or more .xpps files or folders containing them")
    parser.add_argument("--family", type=lambda value: int(value, 0),
                        help="only show the u16@6 raw value for this family")
    parser.add_argument("--limit", type=int, default=3,
                        help="number of most common values to display per word")
    args = parser.parse_args()
    if args.limit < 1:
        parser.error("--limit must be positive")

    resources: list[Path] = []
    for item in args.paths:
        path = item.expanduser().resolve()
        if path.is_dir():
            resources.extend(path.rglob("*.xpps"))
        elif path.is_file() and path.suffix.lower() == ".xpps":
            resources.append(path)
        else:
            parser.error(f"expected an existing .xpps file or folder: {path}")

    by_family: dict[int, list[tuple[Path, bytes]]] = defaultdict(list)
    skipped = 0
    for path in resources:
        try:
            with path.open("rb") as stream:
                prefix = stream.read(WINDOW_SIZE)
        except OSError:
            skipped += 1
            continue
        if len(prefix) < WINDOW_SIZE or prefix[:4] != b"KCAP":
            skipped += 1
            continue
        family = struct.unpack_from("<H", prefix, 6)[0]
        if args.family is None or family == args.family:
            by_family[family].append((path, prefix))

    total = sum(map(len, by_family.values()))
    print(f"Resources mapped: {total:,}; skipped/short/unrecognized: {skipped:,}")
    print("Each row summarizes one aligned u32 position in the first 0xb4 bytes.")
    print("This is a raw-byte census, not a claim that the entire window is a header.")
    for family, entries in sorted(by_family.items()):
        print(f"\nu16@0x06={family} ({len(entries):,} resources)")
        for offset in range(0, WINDOW_SIZE, 4):
            values = Counter(struct.unpack_from("<I", prefix, offset)[0] for _, prefix in entries)
            if len(values) <= 1:
                distribution = f"constant 0x{next(iter(values)):08x}"
            else:
                common = ", ".join(
                    f"0x{value:08x}:{count}" for value, count in values.most_common(args.limit)
                )
                distribution = f"{len(values):,} distinct; common {common}"
            zeros = values.get(0, 0)
            print(f"  @0x{offset:02x}: {distribution}; zero={zeros}/{len(entries)}")
        for path, _ in entries[:2]:
            print(f"  sample: {path.name}")
    if args.family is not None and not total:
        print(f"No KCAP resources with u16@0x06={args.family} were found.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

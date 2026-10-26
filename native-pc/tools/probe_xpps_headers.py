#!/usr/bin/env python3
"""Group local .xpps assets by their first 8 bytes; does not unpack assets."""

from __future__ import annotations

import argparse
import struct
from collections import defaultdict
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game_folder", type=Path)
    parser.add_argument("--limit", type=int, default=20, help="maximum header families to print")
    args = parser.parse_args()
    root = args.game_folder.expanduser().resolve()
    if not root.is_dir():
        parser.error(f"not a directory: {root}")

    groups: dict[tuple[int, int, bytes], list[tuple[str, int]]] = defaultdict(list)
    ids_at_78: dict[bytes, list[str]] = defaultdict(list)
    values_18: defaultdict[int, int] = defaultdict(int)
    values_20: defaultdict[int, int] = defaultdict(int)
    reserved_zero = 0
    checked_header_count = 0
    skipped = 0
    for path in root.rglob("*.xpps"):
        try:
            size = path.stat().st_size
            with path.open("rb") as stream:
                header = stream.read(0xA0)
        except OSError:
            skipped += 1
            continue
        if len(header) < 8 or header[:4] != b"KCAP":
            skipped += 1
            continue
        field_4, field_6 = struct.unpack_from("<HH", header, 4)
        groups[(field_4, field_6, header[8:16])].append(
            (str(path.relative_to(root)), size)
        )
        if len(header) >= 0x88:
            ids_at_78[header[0x78:0x88]].append(str(path.relative_to(root)))
        if len(header) >= 0xA0:
            checked_header_count += 1
            values_18[struct.unpack_from("<I", header, 0x18)[0]] += 1
            values_20[struct.unpack_from("<I", header, 0x20)[0]] += 1
            reserved_zero += header[0x88:0xA0] == bytes(0x18)

    print(f"Folder: {root}")
    print(f"KCAP resources grouped: {sum(map(len, groups.values())):,}")
    print(f"Distinct first-16-byte header families: {len(groups):,}")
    print(f"Skipped/unrecognized: {skipped:,}")
    duplicate_ids = [(value, names) for value, names in ids_at_78.items() if len(names) > 1]
    print(
        f"Candidate bytes@0x78 values: {len(ids_at_78):,} distinct across "
        f"{sum(map(len, ids_at_78.values())):,} resources; "
        f"{len(duplicate_ids):,} values repeat"
    )
    for value, names in sorted(duplicate_ids, key=lambda item: len(item[1]), reverse=True)[:8]:
        print(f"  {value.hex()}: {len(names)} files; " + ", ".join(names[:3]))
    print(f"Raw header constants checked: {checked_header_count:,}")
    print(f"  u32@0x18 values: {dict(sorted(values_18.items()))}")
    print(f"  u32@0x20 values: {dict(sorted(values_20.items()))}")
    print(f"  all-zero bytes@0x88..0x9f: {reserved_zero:,}/{checked_header_count:,}")
    print("Most common families (fields are offsets only; meanings are unknown):")
    for (field_4, field_6, tail), items in sorted(
        groups.items(), key=lambda item: len(item[1]), reverse=True
    )[: max(0, args.limit)]:
        sizes = [size for _, size in items]
        print(
            f"  u16@4={field_4}, u16@6={field_6}, bytes@8={tail.hex(' ')}"
            f" | {len(items):,} files | size {min(sizes):,}..{max(sizes):,}"
        )
        sample_path = root / items[0][0]
        with sample_path.open("rb") as stream:
            sample_header = stream.read(0xB4)
        if len(sample_header) >= 0xB4:
            values = struct.unpack_from("<III", sample_header, 0x18)
            field_98, field_9c, field_a0 = struct.unpack_from("<III", sample_header, 0x98)
            field_b0 = struct.unpack_from("<I", sample_header, 0xB0)[0]
            print(
                f"    raw u32 fields: @0x18={values[0]}, @0x1c={values[1]}, "
                f"@0x20={values[2]}, @0x98={field_98}, @0x9c={field_9c}, "
                f"@0xa0={field_a0}, @0xb0={field_b0}"
            )
        for name, _ in items[:3]:
            print(f"    {name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

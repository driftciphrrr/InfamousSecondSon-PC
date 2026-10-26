#!/usr/bin/env python3
"""Check the raw offset/count/12-byte-array hypothesis in KCAP resources.

This is a bounded, read-only structural probe. It assigns no field semantics
and does not extract, modify, or decode game payloads.
"""

from __future__ import annotations

import argparse
import struct
from collections import defaultdict
from pathlib import Path


def inspect(path: Path) -> tuple[int, int, int, tuple[int, int, int], int, int, bool, bool, tuple[int, int]] | None:
    size = path.stat().st_size
    if size < 0xB4:
        return None
    with path.open("rb") as stream:
        header = stream.read(0xB4)
        if len(header) < 0xB4 or header[:4] != b"KCAP":
            return None
        family = struct.unpack_from("<H", header, 6)[0]
        pointer = struct.unpack_from("<I", header, 0x1C)[0]
        count = struct.unpack_from("<I", header, 0xB0)[0]
        at_or_after_probe_boundary = pointer >= 0xB4
        aligned = pointer % 4 == 0
        if pointer + count * 12 > size:
            return family, pointer, count, (0, 0, 0), -1, -1, at_or_after_probe_boundary, aligned, (0, 0)
        stream.seek(pointer)
        raw = stream.read(count * 12)
    if len(raw) != count * 12:
        return family, pointer, count, (0, 0, 0), -1, -1, at_or_after_probe_boundary, aligned, (0, 0)
    within_file = [0, 0, 0]
    zero_records = 0
    relation_pairs = relation_matches = 0
    for i in range(count):
        record = struct.unpack_from("<III", raw, i * 12)
        zero_records += record == (0, 0, 0)
        for slot, value in enumerate(record):
            within_file[slot] += value < size
        if i + 1 < count:
            next_record = struct.unpack_from("<III", raw, (i + 1) * 12)
            if record[1] != 0 or record[2] != 0 or next_record[2] != 0:
                relation_pairs += 1
                relation_matches += record[2] + record[1] == next_record[2]
    return (
        family, pointer, count, tuple(within_file), pointer + count * 12,
        zero_records, at_or_after_probe_boundary, aligned,
        (relation_matches, relation_pairs),
    )


def show_records(path: Path, pointer: int, count: int, end: int, rows_to_show: int, all_rows: bool) -> None:
    if end < 0:
        return
    with path.open("rb") as stream:
        stream.seek(pointer)
        raw = stream.read(count * 12)
        after = stream.read(24)
    file_size = path.stat().st_size
    matches = []
    for i in range(max(0, count - 1)):
        current = struct.unpack_from("<III", raw, i * 12)
        following = struct.unpack_from("<III", raw, (i + 1) * 12)
        if (current[1] != 0 or current[2] != 0 or following[2] != 0) and current[2] + current[1] == following[2]:
            matches.append(i)
    if all_rows:
        indexes = list(range(count))
    else:
        indexes = list(range(min(rows_to_show, count)))
        indexes.extend(i for i in range(max(rows_to_show, count - rows_to_show), count) if i not in indexes)
    print(f"      candidate array: 0x{pointer:x}..0x{end:x}; {count} x 12-byte rows")
    for i in indexes:
        values = struct.unpack_from("<III", raw, i * 12)
        print(f"        row {i:>4} @0x{pointer + i * 12:x}: {values[0]:08x} {values[1]:08x} {values[2]:08x}")
    print(f"      bytes immediately after candidate array: {after.hex(' ')}")
    if matches:
        shown = ", ".join(str(i) for i in matches[:20])
        if len(matches) > 20:
            shown += ", ..."
        print(f"      raw adjacency match row indices (u32[2]+u32[1] == next u32[2]): {shown}")
        runs: list[tuple[int, int]] = []
        run_start = previous = matches[0]
        for index in matches[1:]:
            if index != previous + 1:
                runs.append((run_start, previous + 1))
                run_start = index
            previous = index
        runs.append((run_start, previous + 1))
        print("      consecutive raw-adjacency runs (row start..exclusive end): " +
              ", ".join(f"{start}..{end}" for start, end in runs))
    block_like = []
    for i in range(count):
        kind, size, offset = struct.unpack_from("<III", raw, i * 12)
        if offset >= end and offset % 16 == 0 and size > 0 and offset + size <= file_size:
            block_like.append((i, kind, size, offset))
    print(
        "      block-like row hypothesis (u32[2] aligned/in-file, u32[1] positive, "
        f"u32[2]+u32[1] <= file size): {len(block_like)} rows"
    )
    for i, kind, size, offset in block_like[:32]:
        print(f"        row {i:>4}: word0=0x{kind:08x}, word1={size:#x}, word2=0x{offset:x}, end=0x{offset + size:x}")
    if len(block_like) > 32:
        print(f"        ... {len(block_like) - 32} more rows")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="+", type=Path,
                        help="one or more .xpps files or folders containing them")
    parser.add_argument("--show-samples", type=int, default=0,
                        help="show up to N representative resources per header family")
    parser.add_argument("--show-rows", type=int, default=3,
                        help="show this many first and last candidate rows for each sample")
    parser.add_argument("--all-rows", action="store_true",
                        help="show every candidate row (best with a single resource path)")
    args = parser.parse_args()
    if args.show_samples < 0 or args.show_rows < 1:
        parser.error("--show-samples cannot be negative and --show-rows must be positive")

    resources: list[Path] = []
    for item in args.paths:
        path = item.expanduser().resolve()
        if path.is_dir():
            resources.extend(path.rglob("*.xpps"))
        elif path.is_file() and path.suffix.lower() == ".xpps":
            resources.append(path)
        else:
            parser.error(f"expected an existing .xpps file or folder: {path}")

    groups: dict[int, list[tuple[Path, int, int, tuple[int, int, int], int, int, bool, bool, tuple[int, int]]]] = defaultdict(list)
    invalid = 0
    for path in resources:
        result = inspect(path)
        if result is None:
            invalid += 1
            continue
        family, pointer, count, within_file, end, zero_records, at_or_after_probe_boundary, aligned, relation = result
        groups[family].append((path, pointer, count, within_file, end, zero_records, at_or_after_probe_boundary, aligned, relation))

    print(f"Resources scanned: {len(resources):,}; invalid/short: {invalid:,}")
    print("Hypothesis only: u32@0x1c is a byte offset, u32@0xb0 is a count, stride is 12 bytes.")
    all_entries = [entry for entries in groups.values() for entry in entries]
    valid_total = sum(1 for entry in all_entries if entry[4] >= 0)
    print(f"Candidate array bound fits: {valid_total:,}/{sum(map(len, groups.values())):,}")
    print(
        f"Additional checks: offset >= 0xb4 in {sum(e[6] for e in all_entries):,}/"
        f"{len(all_entries):,}; 4-byte aligned in {sum(e[7] for e in all_entries):,}/"
        f"{len(all_entries):,}; empty candidate arrays: {sum(e[2] == 0 for e in all_entries):,}"
    )
    nonempty_before_header = [e for e in all_entries if e[2] > 0 and not e[6]]
    empty_before_header = [e for e in all_entries if e[2] == 0 and not e[6]]
    print(
        f"Nonempty regions beginning before 0xb4: {len(nonempty_before_header):,}; "
        f"empty regions with offset before 0xb4: {len(empty_before_header):,}"
    )
    if nonempty_before_header:
        for entry in nonempty_before_header:
            print(f"  candidate below 0xb4: {entry[0].name}: offset=0x{entry[1]:x}, count={entry[2]}")
    relation_matches = sum(e[8][0] for e in all_entries)
    relation_pairs = sum(e[8][1] for e in all_entries)
    print(
        "Raw adjacency hypothesis u32[2](i+1) == u32[2](i) + u32[1](i): "
        f"{relation_matches:,}/{relation_pairs:,} nonzero-related adjacent pairs"
    )
    for family, entries in sorted(groups.items()):
        valid = [entry for entry in entries if entry[4] >= 0]
        zero_rows = sum(entry[5] for entry in valid)
        family_links = sum(entry[8][0] for entry in valid)
        family_pairs = sum(entry[8][1] for entry in valid)
        print(
            f"  u16@6={family}: {len(valid)}/{len(entries)} bounds fit; "
            f"count range {min((e[2] for e in entries), default=0)}..{max((e[2] for e in entries), default=0)}; "
            f"zero rows={zero_rows:,}; raw adjacency={family_links}/{family_pairs}"
        )
        for path, pointer, count, within_file, end, zero_records, at_or_after_probe_boundary, aligned, relation in entries[:args.show_samples]:
            state = "bounds-fit" if end >= 0 else "out-of-bounds"
            print(
                f"    {path.name}: u32@0x1c={pointer}, count@0xb0={count}, "
                f"end=0x{end:x}, {state}, offset-at-or-after-0xb4={at_or_after_probe_boundary}, aligned={aligned}, "
                f"zero-rows={zero_records}, raw-field-values < file size={within_file}, "
                f"raw-adjacency={relation[0]}/{relation[1]}"
            )
            show_records(path, pointer, count, end, args.show_rows, args.all_rows)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

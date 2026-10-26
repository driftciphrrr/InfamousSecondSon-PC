#!/usr/bin/env python3
"""Compare same-purpose KCAP resource variants without extracting or writing data.

Reports exact equality, common prefix, first differing byte positions, and
per-window equality. Optional sampled statistics help distinguish zero-filled
matching windows from nonzero matching bytes. It assigns no meaning to any
region or field.
"""

from __future__ import annotations

import argparse
import math
from collections import Counter
from pathlib import Path


def compare(left: Path, right: Path, window: int, limit_bytes: int,
            stats_equal: int) -> None:
    left_size = left.stat().st_size
    right_size = right.stat().st_size
    compared_limit = min(left_size, right_size, limit_bytes)
    common_prefix = 0
    first_diffs: list[int] = []
    equal_windows = 0
    all_zero_equal_windows = 0
    nonzero_equal_windows = 0
    equal_window_offsets: list[int] = []
    equal_window_stats: list[tuple[int, int, float, int, bytes]] = []
    windows = 0
    prefix_ended = False
    position = 0

    with left.open("rb") as a, right.open("rb") as b:
        while position < compared_limit:
            size = min(window, compared_limit - position)
            a_chunk, b_chunk = a.read(size), b.read(size)
            if a_chunk == b_chunk:
                if not prefix_ended:
                    common_prefix += size
                equal_windows += 1
                equal_window_offsets.append(position)
                if not any(a_chunk):
                    all_zero_equal_windows += 1
                else:
                    nonzero_equal_windows += 1
                if len(equal_window_stats) < stats_equal:
                    counts = Counter(a_chunk)
                    entropy = -sum(
                        (amount / size) * math.log2(amount / size)
                        for amount in counts.values()
                    )
                    equal_window_stats.append((
                        position, counts.get(0, 0), entropy, len(counts), a_chunk[:16]
                    ))
            else:
                if not prefix_ended:
                    mismatch = next(i for i, (x, y) in enumerate(zip(a_chunk, b_chunk)) if x != y)
                    common_prefix += mismatch
                    prefix_ended = True
                for i, (x, y) in enumerate(zip(a_chunk, b_chunk)):
                    if x != y:
                        absolute = position + i
                        if len(first_diffs) < 12:
                            first_diffs.append(absolute)
            windows += 1
            position += size

    print(f"A: {left.name} ({left_size:,} bytes)")
    print(f"B: {right.name} ({right_size:,} bytes)")
    print(f"Equal size: {left_size == right_size}")
    print(f"Compared shared prefix: {compared_limit:,} bytes")
    print(f"Common prefix: {common_prefix:,} bytes (0x{common_prefix:x})")
    if left_size == right_size and common_prefix == left_size:
        print("Exact equality: yes")
    elif common_prefix == compared_limit and compared_limit < min(left_size, right_size):
        print("Exact equality: not established; no differences in compared prefix")
    else:
        print("Exact equality: no")
        print("First differing byte offsets: " + (", ".join(f"0x{x:x}" for x in first_diffs) or "none in shared range"))
    print(f"Equal {window:,}-byte windows: {equal_windows:,}/{windows:,} (window alignment starts at byte 0)")
    print(
        f"Equal windows that are all zero: {all_zero_equal_windows:,}; "
        f"equal windows with nonzero content: {nonzero_equal_windows:,}"
    )
    if equal_window_offsets:
        ranges: list[tuple[int, int]] = []
        start = previous = equal_window_offsets[0]
        for offset in equal_window_offsets[1:]:
            if offset == previous + window:
                previous = offset
                continue
            ranges.append((start, previous + min(window, compared_limit - previous)))
            start = previous = offset
        ranges.append((start, previous + min(window, compared_limit - previous)))
        print("Equal-window ranges: " + ", ".join(
            f"0x{start:x}..0x{end:x}" for start, end in ranges[:12]
        ))
    if equal_window_stats:
        print("Sampled equal-window byte statistics (not format semantics):")
        for offset, zeroes, entropy, unique, prefix in equal_window_stats:
            print(
                f"  0x{offset:x}: zeroes {zeroes:,}/{window:,}, "
                f"unique byte values {unique}, Shannon entropy {max(0.0, entropy):.3f} bits/byte, "
                f"first bytes {prefix.hex(' ')}"
            )
    if left_size != right_size:
        print(f"Size delta: {right_size - left_size:+,} bytes")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("left", type=Path)
    parser.add_argument("right", type=Path)
    parser.add_argument("--window", type=int, default=64 * 1024,
                        help="comparison window in bytes (default: 65536)")
    parser.add_argument("--limit-mib", type=int, default=32,
                        help="maximum prefix to compare per file (default: 32 MiB)")
    parser.add_argument("--stats-equal", type=int, default=0,
                        help="show byte statistics for the first N identical windows")
    args = parser.parse_args()
    if args.window < 1:
        parser.error("--window must be positive")
    if args.limit_mib < 1:
        parser.error("--limit-mib must be positive")
    if args.stats_equal < 0:
        parser.error("--stats-equal cannot be negative")
    for path in (args.left, args.right):
        if not path.is_file() or path.suffix.lower() != ".xpps":
            parser.error(f"expected an existing .xpps file: {path}")
    compare(args.left, args.right, args.window, args.limit_mib * 1024 * 1024,
            args.stats_equal)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

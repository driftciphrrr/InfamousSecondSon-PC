#!/usr/bin/env python3
"""Compare candidate text-record gap fields across localized .xpps resources.

Only printable UTF-8 text/key adjacencies are used as anchors. Field labels
remain hypotheses; this probe writes nothing and does not extract resources.
"""

from __future__ import annotations

import argparse
import re
from collections import Counter
from pathlib import Path


KEY = re.compile(r"[a-z][a-z0-9_]{3,}\Z")


def readable_fields(data: bytes) -> list[tuple[int, str]]:
    result: list[tuple[int, str]] = []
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
                result.append((pos, value))
        pos = end + 1
    return result


def localized_text(value: str) -> bool:
    return not KEY.fullmatch(value) and any(mark in value for mark in " !?.,'\"")


def candidate_pairs(data: bytes) -> list[tuple[int, str, int, str]]:
    fields = readable_fields(data)
    return [
        (text_pos, text, key_pos, key)
        for (text_pos, text), (key_pos, key) in zip(fields, fields[1:])
        if localized_text(text) and KEY.fullmatch(key) and "_" in key
    ]


def candidate_slots(gap: bytes) -> tuple[int, int] | None:
    """Read two candidate little-endian slots from the repeated raw shapes."""
    if len(gap) == 9 and gap[:3] == b"\0\1\0" and gap[-2:] == b"\x08\0":
        first = int.from_bytes(gap[3:5], "little")
        second = int.from_bytes(gap[5:7], "little")
        return first, second
    if len(gap) == 10 and gap[:4] == b"\0\0\1\0" and gap[-2:] == b"\x08\0":
        first = int.from_bytes(gap[4:6], "little")
        second = int.from_bytes(gap[6:8], "little")
        return first, second
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", nargs="+", type=Path, help="localized .xpps files to compare")
    parser.add_argument("--sample", type=int, default=8)
    args = parser.parse_args()
    if args.sample < 0:
        parser.error("--sample cannot be negative")

    by_language: dict[str, dict[str, tuple[str, bytes]]] = {}
    signature_counts: Counter[tuple[int, bytes, bytes]] = Counter()
    gap_count = 0
    recognized_gap_count = 0
    for path_arg in args.resources:
        path = path_arg.expanduser().resolve()
        if path.suffix.lower() != ".xpps" or not path.is_file():
            parser.error(f"not an existing .xpps file: {path}")
        data = path.read_bytes()
        pairs = candidate_pairs(data)
        mapped: dict[str, tuple[str, bytes]] = {}
        for previous, current in zip(pairs, pairs[1:]):
            prev_key_end = data.find(b"\0", previous[2])
            if prev_key_end < 0:
                continue
            gap = data[prev_key_end + 1 : current[0]]
            if len(gap) in (9, 10):
                mapped[current[3]] = (current[1], gap)
                signature_counts[(len(gap), gap[:4], gap[-2:])] += 1
                gap_count += 1
                recognized_gap_count += candidate_slots(gap) is not None
        language = path.stem.removeprefix("lang_").removesuffix("_text_p")
        by_language[language] = mapped
        print(f"{language}: {len(pairs):,} candidate pairs; {len(mapped):,} short-gap records")

    print(f"Total short gaps across files (including duplicate keys): {gap_count:,}")
    print("Most common (length, first 4 bytes, final 2 bytes) signatures:")
    for (length, prefix, suffix), count in signature_counts.most_common(10):
        print(f"  {count:4d} x {length} bytes: {prefix.hex(' ')} ... {suffix.hex(' ')}")
    print(f"Gaps matching one of the repeated raw layouts: {recognized_gap_count}/{gap_count}")

    common_keys = set.intersection(*(set(records) for records in by_language.values())) if by_language else set()
    print(f"Keys with a 9/10-byte preceding gap in every supplied language: {len(common_keys):,}")
    stable_layout = 0
    stable_first = 0
    stable_second = 0
    structured_common = 0
    for key in common_keys:
        parsed = [candidate_slots(records[key][1]) for records in by_language.values()]
        if any(value is None for value in parsed):
            continue
        structured_common += 1
        slots = [value for value in parsed if value is not None]
        gaps = [records[key][1] for records in by_language.values()]
        stable_layout += len({len(gap) for gap in gaps}) == 1
        stable_first += len({value[0] for value in slots}) == 1
        stable_second += len({value[1] for value in slots}) == 1
    print(f"Common keys matching the raw slot layout in every language: {structured_common}")
    print(f"Among them, same gap length / first slot / second slot across all languages: {stable_layout} / {stable_first} / {stable_second}")
    if not common_keys:
        return 0

    offsets = range(0, 9)
    samples = sorted(common_keys)[: args.sample]
    for key in samples:
        print(f"\n{key}")
        for language, records in by_language.items():
            text, gap = records[key]
            values = []
            for offset in offsets:
                if offset + 2 <= len(gap):
                    values.append(f"{offset}:{int.from_bytes(gap[offset:offset + 2], 'little')}")
            print(f"  {language}: UTF8-bytes={len(text.encode('utf-8'))}, chars={len(text)}, gap={gap.hex(' ')}, u16le@={','.join(values)}")

    for width_label, measure in (
        ("UTF8 byte length", lambda text: len(text.encode("utf-8"))),
        ("Unicode character count", len),
    ):
        print(f"\nExact per-language matches to {width_label} by gap offset:")
        for offset in offsets:
            comparable = 0
            matches = 0
            for records in by_language.values():
                for text, gap in records.values():
                    if offset + 2 > len(gap):
                        continue
                    comparable += 1
                    matches += int(int.from_bytes(gap[offset : offset + 2], "little") == measure(text))
            if comparable:
                print(f"  offset {offset}: {matches}/{comparable}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

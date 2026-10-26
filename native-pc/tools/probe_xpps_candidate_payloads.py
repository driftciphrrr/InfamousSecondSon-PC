#!/usr/bin/env python3
"""Fingerprint data at hypothetical KCAP row field-2 offsets, without extracting."""

from __future__ import annotations

import argparse
import math
import struct
import zlib
from collections import Counter
from pathlib import Path


SIGNATURES = {
    b"\x28\xb5\x2f\xfd": "zstd-frame",
    b"\x04\x22\x4d\x18": "lz4-frame",
    b"\x50\x2a\x4d\x18": "lz4-skippable-frame",
}


def entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = Counter(data)
    length = len(data)
    return -sum((count / length) * math.log2(count / length) for count in counts.values())


def inspect(path: Path, sample_limit: int) -> None:
    size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(0xB4)
        if len(header) < 0xB4 or header[:4] != b"KCAP":
            print(f"{path.name}: skipped (short or not KCAP)")
            return
        family = struct.unpack_from("<H", header, 6)[0]
        table = struct.unpack_from("<I", header, 0x1C)[0]
        count = struct.unpack_from("<I", header, 0xB0)[0]
        table_end = table + count * 12
        if table_end > size:
            print(f"{path.name}: candidate region exceeds file bounds")
            return
        stream.seek(table)
        raw = stream.read(count * 12)

        offsets = sorted({
            third for _, _, third in struct.iter_unpack("<III", raw)
            if third >= table_end and third < size and third % 16 == 0
        })
        if not offsets:
            print(f"{path.name}: family={family}; no field-2 values meet the candidate-start filter")
            return

        print(f"\n{path.name}: family={family}, file={size:,} bytes")
        print(f"Candidate row region: 0x{table:x}..0x{table_end:x}, {count} x 12-byte rows")
        print(
            f"Raw third-word values meeting offset >= region-end, < file-size, 16-byte alignment: "
            f"{len(offsets):,} unique starts"
        )

        fingerprints: Counter[bytes] = Counter()
        entropy_bins = Counter()
        compressed = Counter()
        samples = []
        for index, offset in enumerate(offsets):
            span_end = offsets[index + 1] if index + 1 < len(offsets) else size
            span = span_end - offset
            stream.seek(offset)
            prefix = stream.read(min(256, span))
            if not prefix:
                continue
            fingerprints[prefix[:8]] += 1
            h = entropy(prefix)
            entropy_bins["<4.0"] += h < 4.0
            entropy_bins["4.0-6.5"] += 4.0 <= h <= 6.5
            entropy_bins[">6.5"] += h > 6.5
            for signature, label in SIGNATURES.items():
                if prefix.startswith(signature):
                    compressed[label] += 1
            if len(prefix) >= 2:
                cmf, flg = prefix[0], prefix[1]
                if (cmf & 0x0F) == 8 and (cmf >> 4) <= 7 and ((cmf << 8) | flg) % 31 == 0:
                    compressed["zlib-valid-header"] += 1
            samples.append((offset, span, h, prefix[:16]))

    print(f"Next-distinct-start span ranges: {min(s[1] for s in samples):,}..{max(s[1] for s in samples):,} bytes")
    print(f"Entropy of up to 256 bytes per start: {dict(entropy_bins)}")
    print("Most common leading 8-byte fingerprints:")
    for prefix, occurrences in fingerprints.most_common(10):
        print(f"  {prefix.hex(' ')} : {occurrences}")
    print(f"Recognized start signatures: {dict(compressed) if compressed else 'none'}")
    print("Candidate offsets are not proven sub-resource starts. Raw LZ4 blocks and Oodle data do not have a reliable generic magic check here.")
    print(f"Showing up to {sample_limit} offset/span/prefix samples:")
    chosen = samples[: sample_limit // 2] + samples[-(sample_limit - sample_limit // 2) :]
    seen = set()
    for offset, span, h, prefix in chosen:
        if offset in seen:
            continue
        seen.add(offset)
        print(f"  0x{offset:x}: next-start span={span:,}; entropy={h:.2f}; bytes={prefix.hex(' ')}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="+", type=Path,
                        help="one or more .xpps files or folders containing them")
    parser.add_argument("--samples", type=int, default=12,
                        help="maximum first/last offsets to show per file")
    args = parser.parse_args()
    if args.samples < 1:
        parser.error("--samples must be positive")
    files: list[Path] = []
    for item in args.paths:
        path = item.expanduser().resolve()
        if path.is_dir():
            files.extend(path.rglob("*.xpps"))
        elif path.is_file() and path.suffix.lower() == ".xpps":
            files.append(path)
        else:
            parser.error(f"expected an existing .xpps file or folder: {path}")
    for path in files:
        inspect(path, args.samples)
    print("No file payloads were written or extracted.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

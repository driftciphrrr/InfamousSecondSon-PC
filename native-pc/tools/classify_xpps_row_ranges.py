#!/usr/bin/env python3
"""Fingerprint bounded KCAP row-derived ranges without extracting payloads."""

from __future__ import annotations

import argparse
import math
import struct
from collections import Counter
from pathlib import Path


SIGNATURES = {
    b"DDS ": "DDS",
    b"\x89PNG\r\n\x1a\n": "PNG",
    b"RIFF": "RIFF",
    b"\x28\xb5\x2f\xfd": "zstd-frame",
    b"\x04\x22\x4d\x18": "lz4-frame",
    b"\x50\x2a\x4d\x18": "lz4-skippable-frame",
    b"\xabKTX 11\xbb\r\n\x1a\n": "KTX1",
    b"\xabKTX 20\xbb\r\n\x1a\n": "KTX2",
}


def shannon_entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = Counter(data)
    size = len(data)
    return -sum((count / size) * math.log2(count / size) for count in counts.values())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", nargs="+", type=Path,
                        help="one or more local .xpps files")
    parser.add_argument("--sample-bytes", type=int, default=4096,
                        help="maximum bytes per candidate range to fingerprint")
    args = parser.parse_args()
    if not 16 <= args.sample_bytes <= 1_048_576:
        parser.error("--sample-bytes must be between 16 and 1048576")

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
            if table_end > file_size:
                print(f"{path.name}: candidate row region out of file bounds")
                continue
            stream.seek(table_offset)
            raw_rows = stream.read(row_count * 12)
            if len(raw_rows) != row_count * 12:
                print(f"{path.name}: short read of candidate row region")
                continue

            ranges = []
            for row_index, (word0, length, offset) in enumerate(struct.iter_unpack("<III", raw_rows)):
                if (offset >= table_end and offset % 16 == 0 and length > 0 and
                        offset + length <= file_size):
                    stream.seek(offset)
                    sample = stream.read(min(args.sample_bytes, length))
                    ranges.append((row_index, word0, length, offset, sample))

        print(f"\n{path.name}: family={family}, file={file_size:,} bytes")
        print(f"Candidate rows: {row_count}; candidate range filter matched {len(ranges)} rows")
        print("Filter: word2 >= table-end, word2 16-byte aligned, word1 positive, word2+word1 <= file size.")
        if ranges:
            abutting = sum(
                ranges[i][3] + ranges[i][2] == ranges[i + 1][3]
                for i in range(len(ranges) - 1)
            )
            print(f"Adjacent filtered rows with exact end/start match in table order: {abutting}/{max(0, len(ranges) - 1)}")
        for row_index, word0, length, offset, sample in ranges:
            signatures = [name for magic, name in SIGNATURES.items() if sample.startswith(magic)]
            recognized = ",".join(signatures) if signatures else "none"
            print(
                f"  row={row_index:>4} word0=0x{word0:08x} offset=0x{offset:x} "
                f"length=0x{length:x} ({length:,}) entropy[{len(sample)}]={shannon_entropy(sample):.2f} "
                f"prefix={sample[:16].hex(' ')} signatures={recognized}"
            )
        print("These are candidate ranges only; the field meanings and payload formats are not decoded.")
    print("Payload bytes were sampled in memory only; nothing was extracted or written.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

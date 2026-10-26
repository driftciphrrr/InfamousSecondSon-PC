#!/usr/bin/env python3
"""Probe a PSARC archive's special file-name manifest without extracting files."""

from __future__ import annotations

import argparse
import struct
import zlib
from collections import Counter
from pathlib import Path


def unpack_u40(data: bytes) -> int:
    return int.from_bytes(data, "big")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--show-samples", action="store_true", help="print the first ten manifest paths")
    args = parser.parse_args()
    path = args.archive.expanduser().resolve()

    with path.open("rb") as stream:
        header = stream.read(32)
        if len(header) != 32 or header[:4] != b"PSAR":
            parser.error("file does not have a 32-byte PSAR header")
        toc_size = struct.unpack_from(">I", header, 12)[0]
        entry_size, count, block_size = struct.unpack_from(">III", header, 16)
        if entry_size != 30 or count == 0 or block_size == 0:
            parser.error("unsupported PSARC table parameters")

        entries_end = 32 + entry_size * count
        if entries_end > toc_size or toc_size > path.stat().st_size:
            parser.error("TOC bounds are inconsistent with file size")
        stream.seek(32)
        raw_entries = stream.read(entry_size * count)
        entries: list[tuple[int, int, int]] = []
        for index in range(count):
            record = raw_entries[index * entry_size : (index + 1) * entry_size]
            block_index = struct.unpack_from(">I", record, 16)[0]
            raw_length = unpack_u40(record[20:25])
            file_offset = unpack_u40(record[25:30])
            entries.append((block_index, raw_length, file_offset))

        block_table_start = entries_end
        block_table_bytes = toc_size - block_table_start
        if block_table_bytes % 2:
            parser.error("block-size table has an odd byte count")
        block_count = block_table_bytes // 2
        stream.seek(block_table_start)
        raw_block_sizes = stream.read(block_table_bytes)
        block_sizes = struct.unpack(f">{block_count}H", raw_block_sizes)

        first_block, expected_length, data_offset = entries[0]
        blocks_needed = (expected_length + block_size - 1) // block_size
        if not 0 <= first_block <= block_count or first_block + blocks_needed > block_count:
            parser.error("manifest block range is outside the block-size table")
        compressed_sizes = block_sizes[first_block : first_block + blocks_needed]
        if not compressed_sizes:
            parser.error("manifest has no compressed blocks")

        decoded = bytearray()
        cursor = data_offset
        for block_number, compressed_size in enumerate(compressed_sizes):
            raw_block_size = min(block_size, expected_length - len(decoded))
            read_size = compressed_size or raw_block_size
            if cursor + read_size > path.stat().st_size:
                parser.error("manifest block extends beyond archive")
            stream.seek(cursor)
            payload = stream.read(read_size)
            cursor += read_size
            if compressed_size == 0 or compressed_size == raw_block_size:
                decoded.extend(payload[:raw_block_size])
                continue
            block_decoded = None
            errors = []
            for window in (-zlib.MAX_WBITS, zlib.MAX_WBITS, zlib.MAX_WBITS | 32):
                try:
                    block_decoded = zlib.decompress(payload, window)
                    break
                except zlib.error as exc:
                    errors.append(str(exc))
            if block_decoded is None:
                print(f"Manifest probe stopped at indexed block {block_number}.")
                print(f"  Archive: {path.name}")
                print(f"  Entry zero: block index {first_block}, raw size {expected_length:,}")
                print(f"  Data offset: {data_offset:,}; indexed block sizes: {compressed_sizes}")
                print(f"  Decoded before failure: {len(decoded):,} bytes")
                print(f"  Payload prefix: {payload[:16].hex(' ')}")
                print(f"  zlib attempts: {'; '.join(errors)}")
                print("  Result: manifest format/encoding remains unresolved; no files extracted.")
                return 2
            decoded.extend(block_decoded)

    if expected_length > len(decoded):
        parser.error(
            f"manifest declares {expected_length} bytes but decoded only {len(decoded)}"
        )
    manifest = bytes(decoded[:expected_length])
    names = [line for line in manifest.decode("utf-8", errors="replace").splitlines() if line]
    suffixes = Counter(Path(name.replace("\\", "/")).suffix.lower() or "[no extension]" for name in names)
    print(f"Archive: {path.name}")
    print(f"Manifest: {expected_length:,} bytes; {len(names):,} non-empty lines")
    print(f"Decoded blocks: {len(compressed_sizes)}; trailing decoded bytes: {len(decoded) - expected_length}")
    print("Most common filename extensions:")
    for extension, amount in suffixes.most_common(15):
        print(f"  {extension}: {amount:,}")
    if args.show_samples:
        print("First ten manifest entries:")
        for name in names[:10]:
            print(f"  {name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

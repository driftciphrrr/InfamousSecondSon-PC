#!/usr/bin/env python3
"""Validate every entry in a local PSARC without extracting its contents.

The tool decodes one compressed block at a time, discards the decoded bytes,
and checks declared entry lengths and archive bounds. It records no payload.
"""

from __future__ import annotations

import argparse
import struct
import zlib
from collections import Counter
from pathlib import Path


def decode_deflate(payload: bytes, expected_size: int) -> bytes:
    errors: list[str] = []
    for window_bits in (-zlib.MAX_WBITS, zlib.MAX_WBITS, zlib.MAX_WBITS | 32):
        decoder = zlib.decompressobj(window_bits)
        try:
            output = decoder.decompress(payload, expected_size + 1)
            output += decoder.flush()
        except zlib.error as exc:
            errors.append(str(exc))
            continue
        if len(output) == expected_size and decoder.eof and not decoder.unused_data:
            return output
        errors.append(
            f"decoded {len(output)} bytes, eof={decoder.eof}, "
            f"unused={len(decoder.unused_data)}"
        )
    raise ValueError("; ".join(errors))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--max-entries", type=int, default=200_000,
                        help="reject unexpectedly large tables (default: 200000)")
    parser.add_argument("--brief", action="store_true",
                        help="print one compact summary line per archive")
    args = parser.parse_args()
    path = args.archive.expanduser().resolve()
    if not path.is_file():
        parser.error(f"not a file: {path}")
    file_size = path.stat().st_size

    with path.open("rb") as stream:
        header = stream.read(32)
        if len(header) != 32 or header[:4] != b"PSAR":
            parser.error("file does not have a 32-byte PSAR header")
        major, minor = struct.unpack_from(">HH", header, 4)
        compression = header[8:12].decode("ascii", errors="replace")
        toc_size, entry_size, entry_count, block_size, flags = struct.unpack_from(
            ">IIIII", header, 12
        )
        if entry_size != 30 or not entry_count or not block_size:
            parser.error("unsupported PSARC table parameters")
        if entry_count > args.max_entries:
            parser.error(f"entry count {entry_count:,} exceeds --max-entries")
        entries_end = 32 + entry_size * entry_count
        if entries_end > toc_size or toc_size > file_size:
            parser.error("TOC bounds are inconsistent with archive size")
        stream.seek(32)
        raw_entries = stream.read(entry_size * entry_count)
        if len(raw_entries) != entry_size * entry_count:
            parser.error("truncated entry table")
        entries: list[tuple[int, int, int]] = []
        for i in range(entry_count):
            record = raw_entries[i * entry_size:(i + 1) * entry_size]
            block_index = struct.unpack_from(">I", record, 16)[0]
            raw_length = int.from_bytes(record[20:25], "big")
            data_offset = int.from_bytes(record[25:30], "big")
            entries.append((block_index, raw_length, data_offset))

        block_table_bytes = toc_size - entries_end
        if block_table_bytes % 2:
            parser.error("block-size table has an odd byte count")
        block_count = block_table_bytes // 2
        stream.seek(entries_end)
        raw_block_sizes = stream.read(block_table_bytes)
        if len(raw_block_sizes) != block_table_bytes:
            parser.error("truncated block-size table")
        block_sizes = struct.unpack(f">{block_count}H", raw_block_sizes)

        totals = Counter()
        for entry_index, (first_block, raw_length, data_offset) in enumerate(entries):
            needed = (raw_length + block_size - 1) // block_size
            if first_block + needed > block_count:
                parser.error(f"entry {entry_index} exceeds block-size table")
            if raw_length == 0:
                totals["empty_entries"] += 1
                continue
            cursor = data_offset
            decoded_length = 0
            for local_index in range(needed):
                raw_block_length = min(block_size, raw_length - decoded_length)
                compressed_size = block_sizes[first_block + local_index]
                stored = compressed_size == 0 or compressed_size == raw_block_length
                payload_size = raw_block_length if compressed_size == 0 else compressed_size
                if payload_size > block_size or cursor < toc_size or cursor + payload_size > file_size:
                    parser.error(
                        f"entry {entry_index} block {local_index} has invalid data bounds"
                    )
                stream.seek(cursor)
                payload = stream.read(payload_size)
                if len(payload) != payload_size:
                    parser.error(f"entry {entry_index} has a truncated payload block")
                if stored:
                    if payload_size != raw_block_length:
                        parser.error(f"entry {entry_index} has an invalid stored block size")
                    decoded = payload
                    totals["stored_blocks"] += 1
                else:
                    try:
                        decoded = decode_deflate(payload, raw_block_length)
                    except ValueError as exc:
                        parser.error(
                            f"entry {entry_index} block {local_index} failed deflate validation: {exc}"
                        )
                    totals["compressed_blocks"] += 1
                decoded_length += len(decoded)
                cursor += payload_size
                totals["compressed_bytes"] += payload_size
                totals["decoded_bytes"] += len(decoded)
            if decoded_length != raw_length:
                parser.error(
                    f"entry {entry_index} declares {raw_length} bytes, decoded {decoded_length}"
                )
            totals["entries_validated"] += 1

    if args.brief:
        print(
            f"{path.name}: {entry_count} entries, "
            f"{totals['decoded_bytes']} decoded bytes, "
            f"{totals['stored_blocks']} stored blocks, "
            f"{totals['compressed_blocks']} deflate blocks, valid"
        )
        return 0

    print(f"Archive: {path.name}")
    print(f"Size: {file_size:,} bytes")
    print(f"Header: PSARC v{major}.{minor}, {compression}, flags 0x{flags:08x}")
    print(f"Entries: {entry_count:,}; TOC bytes: {toc_size:,}; block size: {block_size:,}")
    print(f"Block-size table entries: {block_count:,}")
    print(f"Non-empty entries validated: {totals['entries_validated']:,}")
    print(f"Empty entries: {totals['empty_entries']:,}")
    print(f"Stored blocks: {totals['stored_blocks']:,}")
    print(f"Deflate blocks: {totals['compressed_blocks']:,}")
    print(f"Validated decoded byte count (discarded): {totals['decoded_bytes']:,}")
    print(f"Compressed/stored payload bytes read: {totals['compressed_bytes']:,}")
    print("Result: every entry block decoded to its declared length; no files extracted.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

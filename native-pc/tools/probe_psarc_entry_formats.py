#!/usr/bin/env python3
"""Inspect bounded decoded entry prefixes from one PSARC, without extraction."""

from __future__ import annotations

import argparse
import hashlib
import struct
import zlib
from collections import Counter
from pathlib import Path


def decompress_block(data: bytes, expected: int) -> bytes:
    failures: list[str] = []
    for bits in (-zlib.MAX_WBITS, zlib.MAX_WBITS, zlib.MAX_WBITS | 32):
        decoder = zlib.decompressobj(bits)
        try:
            result = decoder.decompress(data, expected + 1)
            result += decoder.flush()
        except zlib.error as exc:
            failures.append(str(exc))
            continue
        if len(result) == expected and decoder.eof and not decoder.unused_data:
            return result
        failures.append(f"length={len(result)} eof={decoder.eof} unused={len(decoder.unused_data)}")
    raise ValueError("; ".join(failures))


def read_entry_prefix(stream, entry, block_sizes, block_size: int, prefix_limit: int) -> bytes:
    first_block, raw_length, offset = entry
    if raw_length == 0:
        return b""
    output = bytearray()
    block_index = first_block
    cursor = offset
    while len(output) < min(raw_length, prefix_limit):
        raw_block_length = min(block_size, raw_length - len(output))
        compressed_size = block_sizes[block_index]
        payload_size = raw_block_length if compressed_size == 0 else compressed_size
        stream.seek(cursor)
        payload = stream.read(payload_size)
        if len(payload) != payload_size:
            raise ValueError("truncated entry block")
        if compressed_size == 0 or compressed_size == raw_block_length:
            block = payload
        else:
            block = decompress_block(payload, raw_block_length)
        output.extend(block[:prefix_limit - len(output)])
        cursor += payload_size
        block_index += 1
    return bytes(output)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--prefix", type=int, default=4096,
                        help="maximum decoded bytes per entry (default: 4096)")
    parser.add_argument("--max-entries", type=int, default=200_000)
    parser.add_argument("--show-samples", type=int, default=0,
                        help="print bounded hex prefixes for the first N entries")
    args = parser.parse_args()
    path = args.archive.expanduser().resolve()
    if not path.is_file() or args.prefix < 1:
        parser.error("provide an archive and a positive --prefix")
    if args.show_samples < 0:
        parser.error("--show-samples cannot be negative")

    with path.open("rb") as stream:
        header = stream.read(32)
        if len(header) != 32 or header[:4] != b"PSAR":
            parser.error("file does not have a valid PSARC header")
        toc_size, entry_size, entry_count, block_size = struct.unpack_from(">IIII", header, 12)
        file_size = path.stat().st_size
        table_end = 32 + entry_size * entry_count
        if (entry_size != 30 or not entry_count or entry_count > args.max_entries or
                not block_size or table_end > toc_size or toc_size > file_size or
                (toc_size - table_end) % 2):
            parser.error("unsupported or out-of-bounds PSARC tables")
        stream.seek(32)
        entry_bytes = stream.read(entry_size * entry_count)
        if len(entry_bytes) != entry_size * entry_count:
            parser.error("truncated PSARC entry table")
        entries = []
        for i in range(entry_count):
            rec = entry_bytes[i * entry_size:(i + 1) * entry_size]
            entries.append((
                struct.unpack_from(">I", rec, 16)[0],
                int.from_bytes(rec[20:25], "big"),
                int.from_bytes(rec[25:30], "big"),
            ))
        block_count = (toc_size - table_end) // 2
        stream.seek(table_end)
        block_bytes = stream.read(block_count * 2)
        block_sizes = struct.unpack(f">{block_count}H", block_bytes)

        signatures: Counter[str] = Counter()
        riff_entries = 0
        riff_size_matches = 0
        riff_size_mismatches: Counter[tuple[int, int]] = Counter()
        riff_chunks: Counter[tuple[str, int]] = Counter()
        riff_chunk_ids: Counter[str] = Counter()
        riff_first_chunk_ids: Counter[str] = Counter()
        fmt_core_details: Counter[tuple[int, int, int, int, int, int]] = Counter()
        fmt_avg_bytes: dict[tuple[int, int, int, int, int, int], set[int]] = {}
        fmt_extension_hashes: Counter[str] = Counter()
        data_prefixes: Counter[str] = Counter()
        fmt_data_prefixes: Counter[tuple[int, int, str]] = Counter()
        chunk_sequences: Counter[tuple[str, ...]] = Counter()
        riff_payload_truncated = 0
        riff_directory_truncated = 0
        riff_bad_chunks = 0
        samples: list[tuple[int, bytes]] = []
        for i, (first_block, raw_length, offset) in enumerate(entries):
            needed = (raw_length + block_size - 1) // block_size
            if first_block + needed > block_count:
                parser.error(f"entry {i} exceeds block-size table")
            if raw_length and (offset < toc_size or offset >= file_size):
                parser.error(f"entry {i} has invalid payload offset")
            try:
                prefix = read_entry_prefix(stream, entries[i], block_sizes, block_size, args.prefix)
            except (OSError, ValueError, zlib.error) as exc:
                parser.error(f"entry {i} prefix decode failed: {exc}")
            signature = prefix[:4].decode("ascii", errors="replace")
            signatures[signature] += 1
            if i < args.show_samples:
                samples.append((i, prefix))
            if len(prefix) >= 12 and prefix[:4] == b"RIFF" and prefix[8:12] == b"WAVE":
                riff_entries += 1
                riff_declared = struct.unpack_from("<I", prefix, 4)[0]
                if riff_declared + 8 == raw_length:
                    riff_size_matches += 1
                else:
                    riff_size_mismatches[(raw_length, riff_declared + 8)] += 1
                riff_end = 8 + riff_declared
                chunk_offset = 12
                chunks_seen = 0
                sequence: list[str] = []
                format_identity: tuple[int, int] | None = None
                while chunk_offset < riff_end and chunks_seen < 256:
                    if chunk_offset + 8 > len(prefix):
                        riff_directory_truncated += 1
                        break
                    chunk_id = prefix[chunk_offset:chunk_offset + 4].decode(
                        "ascii", errors="replace"
                    )
                    chunk_length = struct.unpack_from("<I", prefix, chunk_offset + 4)[0]
                    data_start = chunk_offset + 8
                    data_end = data_start + chunk_length
                    if data_end > riff_end:
                        riff_bad_chunks += 1
                        break
                    riff_chunks[(chunk_id, chunk_length)] += 1
                    riff_chunk_ids[chunk_id] += 1
                    sequence.append(chunk_id)
                    if chunks_seen == 0:
                        riff_first_chunk_ids[chunk_id] += 1
                    if chunk_id == "fmt " and chunk_length >= 18 and data_end <= len(prefix):
                        fields = struct.unpack_from("<HHIIHHH", prefix, data_start)
                        tag, channels, rate, average, align, bits, extra_size = fields
                        core = (tag, channels, rate, align, bits, extra_size)
                        fmt_core_details[core] += 1
                        fmt_avg_bytes.setdefault(core, set()).add(average)
                        format_identity = (fields[1], fields[2])
                        extra_start = data_start + 18
                        extra_end = data_start + chunk_length
                        if extra_end <= len(prefix):
                            fmt_extension_hashes[
                                hashlib.sha256(prefix[extra_start:extra_end]).hexdigest()[:16]
                            ] += 1
                    if chunk_id == "data" and data_start + 8 <= len(prefix):
                        data_prefix = prefix[data_start:data_start + 8].hex(" ")
                        data_prefixes[data_prefix] += 1
                        if format_identity is not None:
                            fmt_data_prefixes[(*format_identity, data_prefix)] += 1
                    if data_end > len(prefix):
                        if chunk_id == "data":
                            riff_payload_truncated += 1
                        else:
                            riff_directory_truncated += 1
                        break
                    chunk_offset = data_end + (chunk_length & 1)
                    chunks_seen += 1
                if sequence:
                    chunk_sequences[tuple(sequence)] += 1

    print(f"Archive: {path.name}; entries scanned: {entry_count}; prefix limit: {args.prefix} bytes")
    print("Decoded entry-prefix signatures (no files extracted):")
    for signature, count in signatures.most_common(16):
        print(f"  {signature!r}: {count}")
    print(f"RIFF/WAVE prefixes: {riff_entries}")
    print(f"RIFF declared size matches PSARC entry size: {riff_size_matches}/{riff_entries}")
    if riff_size_mismatches:
        print("RIFF/entry size mismatches (entry bytes, RIFF bytes):")
        for (entry_length, riff_length), count in riff_size_mismatches.most_common(8):
            print(f"  {entry_length}, {riff_length}: {count}")
    if riff_chunks:
        print("Observed RIFF chunk sequences:")
        for sequence, count in chunk_sequences.most_common(8):
            print(f"  {' -> '.join(sequence)}: {count}")
        print("First RIFF chunk IDs:")
        for chunk_id, count in riff_first_chunk_ids.most_common(8):
            print(f"  {chunk_id!r}: {count}")
        print("RIFF chunk IDs (all bounded chunks found in prefixes):")
        for chunk_id, count in riff_chunk_ids.most_common(16):
            print(f"  {chunk_id!r}: {count}")
        print("Common chunk IDs and declared sizes:")
        for (chunk_id, chunk_length), count in riff_chunks.most_common(16):
            print(f"  {chunk_id!r}, {chunk_length} bytes: {count} entries")
    if fmt_core_details:
        print("`fmt ` WAVEFORMATEX core fields (tag, channels, rate, block align, bits, extra size):")
        for fields, count in fmt_core_details.most_common(16):
            tag, channels, rate, align, bits, extra = fields
            avg_values = fmt_avg_bytes[fields]
            average_range = (
                f", avg bytes/sec {min(avg_values)}..{max(avg_values)} "
                f"({len(avg_values)} distinct)"
            )
            print(
                f"  0x{tag:04x}, {channels}, {rate}, {align}, {bits}, {extra}: "
                f"{count} entries{average_range}"
            )
    if fmt_extension_hashes:
        print(
            f"Distinct `fmt ` extension fingerprints: {len(fmt_extension_hashes)} "
            f"across {sum(fmt_extension_hashes.values())} fully scanned extensions"
        )
        for fingerprint, count in fmt_extension_hashes.most_common(8):
            print(f"  sha256[:16]={fingerprint}: {count}")
    if data_prefixes:
        print(f"Distinct 8-byte `data` prefixes: {len(data_prefixes)}")
        for prefix, count in data_prefixes.most_common(8):
            print(f"  {prefix}: {count}")
    if fmt_data_prefixes:
        print("Most common (channel count, sample rate, data-prefix) combinations:")
        for (channels, rate, prefix), count in fmt_data_prefixes.most_common(12):
            print(f"  {channels}, {rate}, {prefix}: {count}")
    if riff_payload_truncated or riff_directory_truncated or riff_bad_chunks:
        print(
            f"Payloads extending beyond prefix: {riff_payload_truncated}; "
            f"chunk directories truncated: {riff_directory_truncated}; "
            f"bounds inconsistencies: {riff_bad_chunks}"
        )
    if samples:
        print("Bounded entry-prefix samples (hex):")
        for index, prefix in samples:
            print(f"  entry {index}: {prefix[:args.prefix].hex(' ')}")
    print("Chunk names and lengths are structural observations; audio codec semantics are not decoded.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

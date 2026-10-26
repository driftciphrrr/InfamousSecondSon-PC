#!/usr/bin/env python3
"""Replace an unchanged-size BC7 DDS texture payload inside an XPPS archive.

The extracted reference DDS identifies the exact source payload. The output DDS
must have matching dimensions, DXGI format, mip count, and payload size. The
input archive is never modified.
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path


class PatchError(Exception):
    pass


def dds_info(data: bytes, path: Path) -> tuple[int, int, int, int, bytes]:
    if len(data) < 128 or data[:4] != b"DDS ":
        raise PatchError(f"{path} is not a valid DDS file")
    if struct.unpack_from("<I", data, 4)[0] != 124:
        raise PatchError(f"{path} has an invalid DDS header size")
    height, width = struct.unpack_from("<II", data, 12)
    mip_count = max(1, struct.unpack_from("<I", data, 28)[0])
    fourcc = data[84:88]
    if fourcc == b"DX10" and len(data) >= 148:
        dxgi_format = struct.unpack_from("<I", data, 128)[0]
        return width, height, mip_count, dxgi_format, data[148:]
    if fourcc == b"DXT5":
        return width, height, mip_count, 0x35545844, data[128:]
    raise PatchError(f"{path} must use a BC7 DX10 or BC3/DXT5 DDS header")


def unique_offset(haystack: bytes, needle: bytes) -> int:
    first = haystack.find(needle)
    if first < 0:
        raise PatchError("reference texture payload was not found in the XPPS archive")
    if haystack.find(needle, first + 1) >= 0:
        raise PatchError("reference payload occurs more than once; refusing an ambiguous patch")
    return first


def swizzle_blocks(linear: bytes, width: int, height: int) -> bytes:
    """Reorder 16-byte BC3/BC7 blocks into the game's 8x8-block Morton tiles."""
    if width % 32 or height % 32:
        raise PatchError("this initial XPPS patch path requires dimensions divisible by 32")
    blocks_w, blocks_h = width // 4, height // 4
    if len(linear) != blocks_w * blocks_h * 16:
        raise PatchError("BC3/BC7 pixel payload size does not match its dimensions")
    output = bytearray(len(linear))
    tile_count_x, tile_count_y = blocks_w // 8, blocks_h // 8

    def deinterleave(value: int) -> tuple[int, int]:
        x = y = 0
        for bit in range(3):
            x |= ((value >> (2 * bit)) & 1) << bit
            y |= ((value >> (2 * bit + 1)) & 1) << bit
        return x, y

    source_block = 0
    for tile_y in range(tile_count_y):
        for tile_x in range(tile_count_x):
            for morton_index in range(64):
                x, y = deinterleave(morton_index)
                dest_x, dest_y = tile_x * 8 + x, tile_y * 8 + y
                dest_block = dest_y * blocks_w + dest_x
                output[source_block * 16 : source_block * 16 + 16] = linear[
                    dest_block * 16 : dest_block * 16 + 16
                ]
                source_block += 1
    return bytes(output)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="original .xpps archive")
    parser.add_argument("reference_dds", type=Path, help="DDS extracted from this archive")
    parser.add_argument("replacement_dds", type=Path, help="replacement DDS with identical format and size")
    parser.add_argument("output", type=Path, help="new archive path; input is never overwritten")
    args = parser.parse_args()

    archive_path = args.archive.resolve()
    output_path = args.output.resolve()
    if archive_path == output_path:
        raise PatchError("output must be a different file; original archive is protected")

    original = args.reference_dds.read_bytes()
    replacement = args.replacement_dds.read_bytes()
    ref_w, ref_h, ref_mips, ref_format, ref_pixels = dds_info(original, args.reference_dds)
    rep_w, rep_h, rep_mips, rep_format, rep_pixels = dds_info(replacement, args.replacement_dds)
    if (ref_w, ref_h, ref_mips, ref_format) != (rep_w, rep_h, rep_mips, rep_format):
        raise PatchError("reference and replacement must have identical dimensions, mip count, and DXGI format")
    if len(ref_pixels) != len(rep_pixels):
        raise PatchError("reference and replacement pixel payload sizes differ")
    if ref_format not in (95, 0x35545844):
        raise PatchError(f"only BC7_UNORM or DXT5 is supported, got format {ref_format}")
    if not ref_pixels:
        raise PatchError("DDS pixel payload is empty")

    pack = bytearray(archive_path.read_bytes())
    texture_id = args.reference_dds.stem.split("_")[0]
    try:
        texture_hash = int(texture_id, 16)
    except ValueError as error:
        raise PatchError("reference DDS filename must begin with its 16-digit texture hash") from error
    hash_bytes = struct.pack("<Q", texture_hash)
    matching_records: list[tuple[int, int]] = []
    search_from = 0
    while True:
        hash_offset = pack.find(hash_bytes, search_from)
        if hash_offset < 0:
            break
        record_offset = hash_offset - 72
        if record_offset >= 0 and record_offset + 52 <= len(pack):
            packed_dimensions = struct.unpack_from("<I", pack, record_offset + 48)[0]
            archive_width = (packed_dimensions & 0x3FFF) + 1
            archive_height = ((packed_dimensions >> 14) & 0x3FFF) + 1
            expected_format = 11 if ref_format == 95 else 8
            if (ref_w, ref_h) == (archive_width, archive_height) and pack[hash_offset + 9] == expected_format:
                matching_records.append((hash_offset, record_offset))
        search_from = hash_offset + 1
    if len(matching_records) != 1:
        raise PatchError(
            f"expected one matching texture metadata record, found {len(matching_records)}"
        )
    hash_offset, record_offset = matching_records[0]
    relative_data_offset = struct.unpack_from("<I", pack, record_offset + 40)[0]
    data_base = struct.unpack_from("<I", pack, 40)[0]
    offset = data_base + relative_data_offset
    swizzled = swizzle_blocks(rep_pixels, rep_w, rep_h)
    if offset + len(swizzled) > len(pack):
        raise PatchError("texture payload extends beyond the XPPS archive")
    pack[offset : offset + len(swizzled)] = swizzled
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(pack)
    print(f"Patched texture payload at archive offset 0x{offset:X} ({len(swizzled)} bytes).")
    print(f"Wrote new archive: {output_path}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except PatchError as error:
        raise SystemExit(f"ERROR: {error}")

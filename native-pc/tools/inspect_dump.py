#!/usr/bin/env python3
"""Read-only inventory of a locally owned PS4 game folder."""

from __future__ import annotations

import argparse
import struct
from collections import Counter
from pathlib import Path


SIGNATURES = (
    (b"\x4f\x15\x3d\x1d", "PlayStation SELF container"),
    (b"\x7fELF", "ELF executable or shared object"),
    (b"PSAR", "PSARC asset archive"),
    (b"KCAP", "KCAP-tagged game resource (internal format not decoded)"),
    (b"\x00PSF", "PlayStation SFO metadata"),
    (b"PK\x03\x04", "ZIP-compatible archive"),
    (b"DDS ", "DirectDraw Surface texture"),
    (b"\x89PNG\r\n\x1a\n", "PNG image"),
    (b"OggS", "Ogg media stream"),
    (b"RIFF", "RIFF media/container"),
)


def describe(path: Path) -> str:
    try:
        with path.open("rb") as stream:
            head = stream.read(16)
    except OSError as exc:
        return f"unreadable ({exc})"
    for magic, label in SIGNATURES:
        if head.startswith(magic):
            return label
    if head.startswith(b"\x00\x00\x00\x01"):
        return "H.264 Annex B stream (start code observed)"
    return "unrecognized"


def psarc_header(path: Path) -> dict[str, int | str]:
    """Read the fixed PSARC header fields for format inventory only."""
    with path.open("rb") as stream:
        header = stream.read(32)
    if len(header) != 32 or header[:4] != b"PSAR":
        return {}
    major, minor = struct.unpack_from(">HH", header, 4)
    toc_length, entry_size, entries, block_size, flags = struct.unpack_from(
        ">IIIII", header, 12
    )
    return {
        "version": f"{major}.{minor}",
        "compression": header[8:12].decode("ascii", errors="replace"),
        "toc_length": toc_length,
        "entry_size": entry_size,
        "entries": entries,
        "block_size": block_size,
        "flags": flags,
        "bounds_ok": int(
            entry_size > 0
            and block_size > 0
            and toc_length >= 32 + entries * entry_size
            and toc_length <= path.stat().st_size
        ),
    }


def read_sfo(path: Path) -> dict[str, str]:
    """Read the small key/value table in param.sfo; never modify the source."""
    import struct

    raw = path.read_bytes()
    if len(raw) < 20 or raw[:4] != b"\x00PSF":
        return {}
    key_start, data_start, count = struct.unpack_from("<III", raw, 8)
    if count > 4096 or 20 + count * 16 > len(raw):
        return {}
    values: dict[str, str] = {}
    for index in range(count):
        entry = 20 + index * 16
        key_offset, kind, length, _capacity, data_offset = struct.unpack_from(
            "<HHIII", raw, entry
        )
        key_at = key_start + key_offset
        value_at = data_start + data_offset
        if key_at >= len(raw) or value_at + length > len(raw):
            continue
        key_end = raw.find(b"\0", key_at)
        if key_end < 0:
            continue
        key = raw[key_at:key_end].decode("ascii", errors="replace")
        value = raw[value_at : value_at + length]
        if kind == 0x0404 and length == 4:
            values[key] = str(struct.unpack("<I", value)[0])
        else:
            values[key] = value.split(b"\0", 1)[0].decode("cp1252", errors="replace")
    return values


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game_folder", type=Path)
    args = parser.parse_args()
    root = args.game_folder.expanduser().resolve()
    if not root.is_dir():
        parser.error(f"not a directory: {root}")

    count = 0
    total_bytes = 0
    extensions: Counter[str] = Counter()
    extension_bytes: Counter[str] = Counter()
    largest: list[tuple[int, Path]] = []
    resource_paths: dict[str, list[Path]] = {".psarc": [], ".xpps": [], ".bsf": []}
    interesting: list[tuple[Path, int, str]] = []
    for path in root.rglob("*"):
        if not path.is_file():
            continue
        try:
            size = path.stat().st_size
        except OSError:
            continue
        count += 1
        total_bytes += size
        extension = path.suffix.lower() or "[no extension]"
        extensions[extension] += 1
        extension_bytes[extension] += size
        largest.append((size, path))
        if extension in resource_paths:
            resource_paths[extension].append(path)
        if path.name.lower() in {"eboot.bin", "param.sfo"} or path.suffix.lower() in {
            ".prx",
            ".sprx",
            ".elf",
        }:
            interesting.append((path, size, describe(path)))

    print(f"Folder: {root}")
    print(f"Files: {count:,}")
    print(f"Total size: {total_bytes / (1024 ** 3):.2f} GiB")
    print("File types:")
    for extension, amount in extensions.most_common(20):
        size_gib = extension_bytes[extension] / (1024 ** 3)
        print(f"  {extension}: {amount:,} files, {size_gib:.2f} GiB")
    print("Largest files:")
    for size, path in sorted(largest, reverse=True)[:15]:
        print(f"  {path.relative_to(root)} | {size / (1024 ** 2):.1f} MiB")
    print("\nExecutables and system metadata:")
    for path, size, signature in sorted(interesting):
        print(f"  {path.relative_to(root)} | {size:,} bytes | {signature}")

    metadata = read_sfo(root / "sce_sys" / "param.sfo")
    if metadata:
        print("\nGame metadata:")
        for key in ("TITLE", "TITLE_ID", "APP_VER", "VERSION", "CATEGORY"):
            if key in metadata:
                print(f"  {key}: {metadata[key]}")

    print("\nRepresentative content containers (signature only):")
    shown = 0
    for extension in (".psarc", ".xpps", ".bsf"):
        candidates = sorted(root.rglob(f"*{extension}"))[:2]
        for path in candidates:
            try:
                size = path.stat().st_size
            except OSError:
                continue
            print(f"  {path.relative_to(root)} | {size:,} bytes | {describe(path)}")
            if extension == ".psarc":
                header = psarc_header(path)
                if header:
                    print(
                        "    header: "
                        f"v{header['version']}, {header['compression']}, "
                        f"{header['entries']:,} entries, "
                        f"{header['block_size']:,}-byte blocks, "
                        f"TOC entry size {header['entry_size']}"
                    )
            shown += 1
    if not shown:
        print("  No recognized container samples found.")

    archives = [psarc_header(path) for path in resource_paths[".psarc"]]
    valid_archives = [header for header in archives if header]
    if archives:
        variants = Counter(
            (
                header["version"],
                header["compression"],
                header["entry_size"],
                header["block_size"],
            )
            for header in valid_archives
        )
        print("\nHeader consistency scan:")
        bounded = sum(header["bounds_ok"] for header in valid_archives)
        print(f"  PSARC: {bounded}/{len(archives)} headers pass basic size bounds")
        for (version, compression, entry_size, block_size), amount in variants.items():
            print(
                f"    {amount} archives: v{version}, {compression}, "
                f"entry size {entry_size}, block size {block_size}"
            )
    for extension in (".xpps", ".bsf"):
        matches = 0
        prefixes: Counter[str] = Counter()
        for path in resource_paths[extension]:
            try:
                with path.open("rb") as stream:
                    head = stream.read(16)
            except OSError:
                continue
            if extension == ".xpps" and head.startswith(b"KCAP"):
                matches += 1
                prefixes[head[:8].hex(" ")] += 1
            elif extension == ".bsf" and head.startswith(b"\x00\x00\x00\x01"):
                matches += 1
        label = "KCAP header" if extension == ".xpps" else "H.264 start code"
        print(f"  {extension}: {matches}/{len(resource_paths[extension])} begin with {label}")
        if extension == ".xpps":
            print("    common first 8 bytes:")
            for prefix, amount in prefixes.most_common(8):
                print(f"      {prefix}: {amount} files")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Look for common embedded media signatures in a bounded .xpps prefix."""

from __future__ import annotations

import argparse
import re
import zlib
from pathlib import Path


MAGICS = {
    b"DDS ": "DDS",
    b"\x89PNG\r\n\x1a\n": "PNG",
    b"OggS": "Ogg",
    b"RIFF": "RIFF",
    b"PSAR": "PSARC",
    b"\x7fELF": "ELF",
    b"\xabKTX 11\xbb\r\n\x1a\n": "KTX 1",
    b"\xabKTX 20\xbb\r\n\x1a\n": "KTX 2",
    b"glTF": "glTF",
}
ZLIB_HEADERS = (b"\x78\x01", b"\x78\x5e", b"\x78\x9c", b"\x78\xda")


def offsets_of(data: bytes, needle: bytes, limit: int = 12) -> list[int]:
    offsets: list[int] = []
    start = 0
    while len(offsets) < limit:
        found = data.find(needle, start)
        if found < 0:
            break
        offsets.append(found)
        start = found + 1
    return offsets


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resource", type=Path)
    parser.add_argument("--scan-mib", type=int, default=1, help="prefix size to scan (max 16 MiB)")
    args = parser.parse_args()
    path = args.resource.expanduser().resolve()
    if path.suffix.lower() != ".xpps" or not path.is_file():
        parser.error("provide an existing .xpps file")
    if not 1 <= args.scan_mib <= 16:
        parser.error("--scan-mib must be between 1 and 16")
    with path.open("rb") as stream:
        data = stream.read(args.scan_mib * 1024 * 1024)

    print(f"Resource: {path.name} ({path.stat().st_size:,} bytes)")
    print(f"Scanned prefix: {len(data):,} bytes")
    print(f"Header: {data[:32].hex(' ')}")
    found_any = False
    for signature, label in MAGICS.items():
        offsets = offsets_of(data[16:], signature)
        if offsets:
            found_any = True
            print(f"  {label}: {len(offsets)}+ occurrence(s) at {', '.join(hex(o + 16) for o in offsets)}")
    for signature in ZLIB_HEADERS:
        offsets = offsets_of(data[16:], signature, limit=2048)
        if offsets:
            valid: list[tuple[int, int, int, bool]] = []
            for relative in offsets:
                absolute = relative + 16
                decoder = zlib.decompressobj()
                try:
                    output = decoder.decompress(data[absolute:], 1024 * 1024)
                except zlib.error:
                    continue
                if output:
                    consumed = len(data) - absolute - len(decoder.unused_data)
                    valid.append((absolute, len(output), consumed, decoder.eof))
            if valid:
                found_any = True
                print(f"  valid zlib streams with header {signature.hex()}: {len(valid)}")
                for offset, output_size, consumed, ended in valid[:8]:
                    state = "complete" if ended else "prefix/over 1 MiB"
                    print(f"    at {offset:#x}: output-prefix {output_size:,}, input {consumed:,}, {state}")
    if not found_any:
        print("  No scanned common media/container signatures found after the 16-byte prefix.")
    strings = list(re.finditer(rb"[\x20-\x7e]{8,}", data[16:]))
    if strings:
        print(f"Printable text runs (first {min(12, len(strings))} of {len(strings)}):")
        for match in strings[:12]:
            offset = match.start() + 16
            value = match.group()[:120].decode("ascii", errors="replace")
            print(f"  {offset:#x}: {value}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

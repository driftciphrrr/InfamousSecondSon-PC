#!/usr/bin/env python3
"""Inspect manually selected index-like spans and preceding vertex-stride hypotheses.

This bounded probe does not decode KCAP or assign a format. It is intended to
compare simple layouts against the repeated low-u16 patterns found in one row.
"""

from __future__ import annotations

import argparse
import math
import struct
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resource", type=Path)
    parser.add_argument("--row", type=int, default=10)
    parser.add_argument("--batch", action="append", required=True, metavar="OFFSET:COUNT",
                        help="row-relative u16 index span; repeat for each candidate batch")
    parser.add_argument("--strides", default="4,6,8,12,16",
                        help="comma-separated candidate byte strides (default: 4,6,8,12,16)")
    parser.add_argument("--max-vertices", type=int, default=4096)
    args = parser.parse_args()
    path = args.resource.expanduser().resolve()
    if not path.is_file() or path.suffix.lower() != ".xpps":
        parser.error("provide an existing local .xpps resource")
    if args.row < 0 or args.max_vertices < 3:
        parser.error("row must be nonnegative and max-vertices at least three")
    try:
        batches = [tuple(int(part, 0) for part in value.split(":")) for value in args.batch]
        strides = sorted(set(int(value, 0) for value in args.strides.split(",")))
    except ValueError:
        parser.error("batches must be OFFSET:COUNT and strides must be integers")
    if any(len(batch) != 2 for batch in batches):
        parser.error("each --batch must be OFFSET:COUNT")
    if any(stride < 4 or stride > 256 for stride in strides):
        parser.error("candidate strides must be between 4 and 256 bytes")
    if any(offset < 0 or count < 3 or count % 3 for offset, count in batches):
        parser.error("offsets must be nonnegative and index counts divisible by three")

    size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(0xB4)
        if len(header) < 0xB4 or header[:4] != b"KCAP":
            parser.error("resource has no complete KCAP probe header")
        table = struct.unpack_from("<I", header, 0x1C)[0]
        rows = struct.unpack_from("<I", header, 0xB0)[0]
        table_end = table + rows * 12
        if table_end > size or args.row >= rows:
            parser.error("candidate row table or selected row is out of bounds")
        stream.seek(table + args.row * 12)
        kind, length, base = struct.unpack("<III", stream.read(12))
        if base < table_end or base % 16 or not length or base + length > size or length > 16 * 1024 * 1024:
            parser.error("selected row fails bounded candidate-range checks")
        parsed: list[tuple[int, int, tuple[int, ...]]] = []
        for offset, count in batches:
            if offset + count * 2 > length:
                parser.error(f"batch 0x{offset:x}:{count} exceeds selected row")
            stream.seek(base + offset)
            values = struct.unpack("<" + "H" * count, stream.read(count * 2))
            if not values or max(values) + 1 > args.max_vertices:
                parser.error(f"batch at 0x{offset:x} implies too many vertices")
            parsed.append((offset, count, values))

        print(f"{path.name}: row={args.row}, word0=0x{kind:08x}, range=0x{base:x}+0x{length:x}")
        print("Candidate layouts below are byte-alignment observations, not decoded semantics.")
        for offset, count, indices in parsed:
            vertex_count = max(indices) + 1
            index_end = offset + count * 2
            print(f"\nindex-like span +0x{offset:x}: {count} u16, {count // 3} triangles, "
                  f"max index {max(indices)}, inferred minimum vertex count {vertex_count}")
            for stride in strides:
                byte_count = vertex_count * stride
                vertex_offset = offset - byte_count
                if vertex_offset < 0:
                    continue
                # Check whether the proposed bytes overlap another manually selected index span.
                overlaps = [f"+0x{other_offset:x}" for other_offset, other_count, _ in parsed
                            if other_offset != offset and
                            vertex_offset < other_offset + other_count * 2 and
                            other_offset < offset]
                extra = " overlaps prior selected index span " + ", ".join(overlaps) if overlaps else ""
                record = f"  stride {stride:>3}: preceding bytes +0x{vertex_offset:x}..+0x{offset:x}{extra}"
                if stride >= 6:
                    points: list[tuple[float, float, float]] = []
                    valid = True
                    for vertex in range(vertex_count):
                        stream.seek(base + vertex_offset + vertex * stride)
                        raw = stream.read(6)
                        xyz = struct.unpack("<hhh", raw)
                        points.append(tuple(component / 32767.0 for component in xyz))
                        valid &= all(math.isfinite(component) for component in points[-1])
                    mins = tuple(min(point[axis] for point in points) for axis in range(3))
                    maxs = tuple(max(point[axis] for point in points) for axis in range(3))
                    record += f"; i16x3 bounds {mins!r}..{maxs!r}; finite={valid}"
                print(record)
            print(f"  index data ends at +0x{index_end:x}; raw prefix: "
                  + ", ".join(map(str, indices[:18])))
    print("No payload was written and no game data was modified.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

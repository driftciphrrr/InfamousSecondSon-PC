#!/usr/bin/env python3
"""Export a manually selected candidate i16x3/u16 mesh from a local KCAP file.

This is an experimental hypothesis exporter, not a general .xpps decoder.
It reads one candidate row in memory and writes only the requested OBJ file.
"""

from __future__ import annotations

import argparse
import math
import struct
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resource", type=Path)
    parser.add_argument("output", type=Path,
                        help="separate OBJ output path (must not be inside the game dump)")
    parser.add_argument("--row", type=int, default=10,
                        help="candidate 12-byte row index (default: 10)")
    parser.add_argument("--index-offset", type=lambda value: int(value, 0), required=True,
                        help="byte offset relative to the candidate row where u16 indices begin")
    parser.add_argument("--index-count", type=int, required=True,
                        help="number of index values to export; must be a multiple of three")
    parser.add_argument("--vertex-format", choices=("snorm16x3",), default="snorm16x3",
                        help="candidate position interpretation")
    parser.add_argument("--vertex-stride", type=int, choices=(6, 8), default=6,
                        help="candidate byte stride; first three i16 values are xyz (default: 6)")
    args = parser.parse_args()
    path = args.resource.expanduser().resolve()
    output = args.output.expanduser().resolve()
    if not path.is_file() or path.suffix.lower() != ".xpps":
        parser.error("provide an existing local .xpps resource")
    if args.row < 0 or args.index_offset < 0:
        parser.error("row and index offset must be nonnegative")
    if args.index_count < 3 or args.index_count % 3:
        parser.error("index-count must be at least three and divisible by three")
    game_root = next((parent for parent in (path.parent, *path.parents)
                      if (parent / "sce_sys" / "param.sfo").is_file()), None)
    if output == path or (game_root is not None and
                          (output == game_root or game_root in output.parents)):
        parser.error("OBJ output must be outside the game dump directory")
    if game_root is None and (output == path.parent or path.parent in output.parents):
        parser.error("could not identify dump root; keep OBJ output outside the resource directory")

    file_size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(0xB4)
        if len(header) < 0xB4 or header[:4] != b"KCAP":
            parser.error("resource has no complete KCAP probe header")
        table_offset = struct.unpack_from("<I", header, 0x1C)[0]
        row_count = struct.unpack_from("<I", header, 0xB0)[0]
        table_end = table_offset + row_count * 12
        if table_end > file_size or args.row >= row_count:
            parser.error("candidate row table is out of file bounds")
        stream.seek(table_offset + args.row * 12)
        row_kind, row_length, row_offset = struct.unpack("<III", stream.read(12))
        if (row_offset < table_end or row_offset % 16 or row_length == 0 or
                row_offset + row_length > file_size or row_length > 16 * 1024 * 1024):
            parser.error("selected row fails the bounded in-file range filter")
        if args.index_offset + args.index_count * 2 > row_length:
            parser.error("requested index span exceeds the selected candidate row")

        stream.seek(row_offset + args.index_offset)
        raw_indices = stream.read(args.index_count * 2)
        indices = struct.unpack("<" + "H" * args.index_count, raw_indices)
        vertex_count = max(indices) + 1
        if vertex_count < 3 or vertex_count > 4096:
            parser.error(f"inferred vertex count {vertex_count} is outside safety bounds")
        vertex_bytes = vertex_count * args.vertex_stride
        if args.index_offset < vertex_bytes:
            parser.error("there are not enough preceding bytes for inferred i16x3 vertices")
        vertex_offset = row_offset + args.index_offset - vertex_bytes
        stream.seek(vertex_offset)
        raw_vertex_records = stream.read(vertex_bytes)
        if len(raw_vertex_records) != vertex_bytes:
            parser.error("short read of candidate vertex records")

    vertices = []
    for i in range(vertex_count):
        signed = struct.unpack_from("<hhh", raw_vertex_records, i * args.vertex_stride)
        vertices.append(tuple(component / 32767.0 for component in signed))
    if any(index >= vertex_count for index in indices):
        parser.error("an index exceeds the inferred vertex count")

    nondegenerate = 0
    for a, b, c in zip(indices[0::3], indices[1::3], indices[2::3]):
        p, q, r = vertices[a], vertices[b], vertices[c]
        u = tuple(q[i] - p[i] for i in range(3))
        v = tuple(r[i] - p[i] for i in range(3))
        cross = (u[1] * v[2] - u[2] * v[1],
                 u[2] * v[0] - u[0] * v[2],
                 u[0] * v[1] - u[1] * v[0])
        if math.sqrt(sum(component * component for component in cross)) > 1e-8:
            nondegenerate += 1
    if nondegenerate == 0:
        parser.error("candidate i16x3 vertices produce no nondegenerate triangles")

    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("w", encoding="ascii", newline="\n") as obj:
        obj.write("# Experimental KCAP mesh hypothesis; not a verified general decoder.\n")
        obj.write(f"# source={path.name} row={args.row} word0=0x{row_kind:08x}\n")
        obj.write(f"# vertex_format={args.vertex_format} stride={args.vertex_stride} candidate row-relative index offset=0x{args.index_offset:x}\n")
        for x, y, z in vertices:
            obj.write(f"v {x:.9g} {y:.9g} {z:.9g}\n")
        for a, b, c in zip(indices[0::3], indices[1::3], indices[2::3]):
            obj.write(f"f {a + 1} {b + 1} {c + 1}\n")

    print(f"Source: {path}")
    print(f"Candidate row {args.row}: word0=0x{row_kind:08x}, offset=0x{row_offset:x}, length=0x{row_length:x}")
    print(f"Candidate vertices: {vertex_count} {args.vertex_format} records, stride {args.vertex_stride}, at 0x{vertex_offset:x}")
    print(f"Candidate triangle indices: {args.index_count} u16 values at 0x{row_offset + args.index_offset:x}")
    print(f"Nondegenerate triangles under this interpretation: {nondegenerate}/{args.index_count // 3}")
    print(f"Written separate preview: {output}")
    print("All field interpretations remain hypotheses; the source resource was read only.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Index every texture descriptor in a dump's .xpps files by name hash.

Materials bind textures by the 8-byte hash stored at texture-section +0x48
(T# site + 0x20); textures are shared across packs (tiles, *.hires packs,
characters, ...). Output CSV: hash,file,site,format,width,height,tiling,
file_offset (texel data, absolute in the file),pitch,dfmt,nfmt,last_level
so a runtime can read mip 0 without loading the whole pack.
Read-only; writes only the CSV path given.

Usage: index_textures.py <dump_or_cache_dir> <out.csv>
"""
from __future__ import annotations

import csv
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_pack  # noqa: E402
import xpps_texture  # noqa: E402


def main(root, out_csv):
    files = sorted(os.path.join(d, n) for d, _, ns in os.walk(root) for n in ns if n.endswith('.xpps'))
    seen = 0
    with open(out_csv, 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['hash', 'file', 'site', 'format', 'width', 'height', 'tiling', 'file_offset', 'pitch', 'dfmt',
                    'nfmt', 'last_level'])
        for i, path in enumerate(files):
            try:
                pk = xpps_pack.load(path)
            except Exception as e:  # noqa: BLE001 - tiny stubs and odd packs
                print(f'skip {os.path.basename(path)}: {e}', file=sys.stderr)
                continue
            for t in xpps_texture.find_textures(pk):
                h = struct.unpack_from('<Q', pk.raw, pk.data_start + t.site + 0x20)[0]
                w.writerow([f'{h:016x}', os.path.relpath(path, root), f'0x{t.site:x}', t.fmt(), t.width,
                            t.height, t.tiling, pk.data_start + t.base, t.pitch, t.dfmt, t.nfmt, t.last_level])
                seen += 1
            if i % 100 == 0:
                print(f'{i}/{len(files)} files, {seen} textures', file=sys.stderr)
    print(f'done: {len(files)} files, {seen} textures', file=sys.stderr)


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])

#!/usr/bin/env python3
"""Survey every .xpps under a dump folder: container parse, relocation sanity,
and draw-record decode coverage. Read-only; prints a summary table."""
from __future__ import annotations

import collections
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_mesh  # noqa: E402
import xpps_pack  # noqa: E402


def main(root):
    files = []
    for d, _, names in os.walk(root):
        files += [os.path.join(d, n) for n in names if n.lower().endswith('.xpps')]
    files.sort()
    stats = collections.Counter()
    by_family = collections.defaultdict(lambda: [0, 0, 0, 0])  # files, with meshes, records, tris
    errors = []
    top = []
    for path in files:
        try:
            pk = xpps_pack.load(path)
        except Exception as e:  # noqa: BLE001
            errors.append((path, str(e)))
            continue
        stats['parsed'] += 1
        bad = sum(1 for s in pk.reloc_groups.get(0, []) if s + 8 <= pk.data_size and pk.u64(s) >= pk.data_size)
        if bad:
            stats['files_with_bad_pointers'] += 1
        recs = xpps_mesh.find_records(pk)
        valid = 0
        tris = 0
        for r in recs:
            idx = xpps_mesh.decode_indices(pk, r)
            if idx and max(idx) < r.streams[0].count:
                valid += 1
                tris += r.tris
            else:
                stats['invalid_records'] += 1
        fam = by_family[pk.family]
        fam[0] += 1
        if valid:
            fam[1] += 1
            stats['files_with_meshes'] += 1
        fam[2] += valid
        fam[3] += tris
        stats['records'] += valid
        stats['triangles'] += tris
        top.append((tris, os.path.basename(path), valid))
    print(f'files: {len(files)}')
    for k, v in stats.items():
        print(f'{k}: {v}')
    print(f'parse errors: {len(errors)}')
    for p, e in errors[:10]:
        print(f'   {os.path.basename(p)}: {e}')
    print('family  files  with-meshes  records  triangles')
    for fam, (n, m, r, t) in sorted(by_family.items()):
        print(f'{fam:6d} {n:6d} {m:12d} {r:8d} {t:10d}')
    print('largest:')
    for t, name, r in sorted(top, reverse=True)[:15]:
        print(f'   {name}: {r} records, {t} tris')


if __name__ == '__main__':
    main(sys.argv[1])

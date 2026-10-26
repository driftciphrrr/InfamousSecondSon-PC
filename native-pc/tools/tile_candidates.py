#!/usr/bin/env python3
"""Build per-tile candidate grid cells from a grid-mode registration CSV.

City tiles are numbered row-major (rows by ascending y, then ascending x)
over each district's grid of 100 m cells. Confident registrations whose
cells follow that order (longest increasing subsequence by tile number) are
trusted anchors; every other tile may only occupy free cells that lie
between its trusted numeric neighbours in row-major order.

Usage: tile_candidates.py grid.csv anchors_out.csv candidates_out.txt
"""
from __future__ import annotations

import bisect
import csv
import re
import sys


def read_csv(path):
    raw = open(path, 'rb').read(2)
    enc = 'utf-16' if raw in (b'\xff\xfe', b'\xfe\xff') else 'utf-8-sig'
    return list(csv.DictReader(open(path, encoding=enc)))


def lis(items):
    """Longest strictly increasing subsequence of items[i][1] (row-major key)."""
    tails, tails_idx, prev = [], [], [None] * len(items)
    for i, (_, key) in enumerate(items):
        j = bisect.bisect_left(tails, key)
        if j == len(tails):
            tails.append(key); tails_idx.append(i)
        else:
            tails[j] = key; tails_idx[j] = i
        prev[i] = tails_idx[j - 1] if j else None
    out, i = [], tails_idx[-1] if tails_idx else None
    while i is not None:
        out.append(items[i]); i = prev[i]
    return out[::-1]


def main(grid_csv, anchors_out, cand_out, margin=1):
    rows = read_csv(grid_csv)
    anchors_all, cand_lines = [], []
    for letter in sorted({r['tile'][0] for r in rows}):
        tiles = {}
        for r in rows:
            m = re.fullmatch(letter + r'(\d+)', r['tile'])
            if m:
                tiles[int(m.group(1))] = r
        conf = sorted((n, (int(r['dy_cm']) // 10000, int(r['dx_cm']) // 10000))
                      for n, r in tiles.items() if r['dx_cm'] and float(r['runner_up_ratio']) < 0.9)
        # District tiles are contiguous: drop confident cells with no confident
        # 8-neighbour (isolated wrong matches), then enforce numbering order.
        cells = {k for _, k in conf}
        conf = [(n, k) for n, k in conf
                if any((k[0] + dy, k[1] + dx) in cells for dy in (-1, 0, 1) for dx in (-1, 0, 1) if dy or dx)]
        trusted = lis(conf)
        if len(trusted) < 4:
            continue
        nums = [n for n, _ in trusted]
        keys = [k for _, k in trusted]
        occupied = set(keys)
        ys = [k[0] for k in keys]; xs = [k[1] for k in keys]
        y0, y1, x0, x1 = min(ys) - margin, max(ys) + margin, min(xs) - margin, max(xs) + margin
        free = [(y, x) for y in range(y0, y1 + 1) for x in range(x0, x1 + 1) if (y, x) not in occupied]
        for n, k in trusted:
            anchors_all.append((f'{letter}{n}', k[1], k[0]))
        for n in sorted(tiles):
            if n in nums:
                continue
            i = bisect.bisect_left(nums, n)
            lo = keys[i - 1] if i else (y0 - 1, x0 - 1)
            hi = keys[i] if i < len(keys) else (y1 + 1, x1 + 1)
            cands = [c for c in free if lo < c < hi]
            if cands:
                cand_lines.append(f'{letter}{n} ' + ' '.join(f'{x} {y}' for y, x in cands))
        print(f'{letter}: {len(trusted)} trusted anchors of {len(conf)} confident; '
              f'grid x {x0}..{x1}, y {y0}..{y1}', file=sys.stderr)
    with open(anchors_out, 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['tile', 'x100m', 'y100m'])
        w.writerows(anchors_all)
    with open(cand_out, 'w') as f:
        f.write('\n'.join(cand_lines) + '\n')


if __name__ == '__main__':
    main(*sys.argv[1:4])

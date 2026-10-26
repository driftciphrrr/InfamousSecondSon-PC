#!/usr/bin/env python3
"""Solve the tile layout from trusted anchors and per-cell candidate scores.

Between consecutive trusted anchors (row-major order), the missing tile
numbers must occupy free cells in the same order. For each gap this solves
an order-preserving assignment minimising the summed height residual (rms),
with a fixed penalty for leaving a tile unplaced (tiles can be off-grid
specials such as interiors).

Usage: solve_tile_layout.py anchors.csv candidates_scores.csv out.csv
Output CSV: tile,dx_cm,dy_cm,source  (source = anchor | solved)
"""
from __future__ import annotations

import collections
import csv
import re
import sys

GRID_CM = 10000
UNPLACED_PENALTY = 12.0  # metres of rms; above this a tile is left out


def read(path):
    raw = open(path, 'rb').read(2)
    enc = 'utf-16' if raw in (b'\xff\xfe', b'\xfe\xff') else 'utf-8-sig'
    return list(csv.reader(open(path, encoding=enc)))


def split(tile):
    m = re.fullmatch(r'([a-z])(\d+)', tile)
    return (m.group(1), int(m.group(2))) if m else (None, None)


def main(anchors_csv, scores_csv, out_csv):
    anchors = collections.defaultdict(dict)  # letter -> num -> (y, x)
    for row in read(anchors_csv)[1:]:
        letter, n = split(row[0])
        anchors[letter][n] = (int(row[2]), int(row[1]))
    scores = collections.defaultdict(dict)  # tile -> (y, x) -> rms
    for row in read(scores_csv):
        if len(row) < 7 or row[0] == 'tile' or not row[1]:
            continue
        scores[row[0]][(int(row[2]) // GRID_CM, int(row[1]) // GRID_CM)] = float(row[4])
    out = []
    for letter, fixed in anchors.items():
        for n, (y, x) in fixed.items():
            out.append((f'{letter}{n}', x * GRID_CM, y * GRID_CM, 'anchor'))
        nums = sorted(fixed)
        occupied = set(fixed.values())
        pending = sorted(split(t)[1] for t in scores if split(t)[0] == letter)
        # Group pending tiles by the anchor gap they fall in.
        gaps = collections.defaultdict(list)
        for n in pending:
            lo = max((a for a in nums if a < n), default=None)
            gaps[lo].append(n)
        for lo, tiles in gaps.items():
            hi = min((a for a in nums if lo is None or a > lo), default=None)
            lo_key = fixed[lo] if lo is not None else (-10**9, -10**9)
            hi_key = fixed[hi] if hi is not None else (10**9, 10**9)
            cells = sorted({c for n in tiles for c in scores[f'{letter}{n}']
                            if lo_key < c < hi_key and c not in occupied})
            # DP over (tile i, cell j): order-preserving matching, tiles may skip.
            m, k = len(tiles), len(cells)
            INF = float('inf')
            cost = [[INF] * (k + 1) for _ in range(m + 1)]
            back = [[None] * (k + 1) for _ in range(m + 1)]
            for j in range(k + 1):
                cost[0][j] = 0.0
            for i in range(1, m + 1):
                cost[i][0] = cost[i - 1][0] + UNPLACED_PENALTY
                back[i][0] = ('skip', 0)
                s = scores[f'{letter}{tiles[i - 1]}']
                for j in range(1, k + 1):
                    best, arg = cost[i][j - 1], ('cell-skip', j - 1)
                    if cost[i - 1][j] + UNPLACED_PENALTY < best:
                        best, arg = cost[i - 1][j] + UNPLACED_PENALTY, ('skip', j)
                    r = s.get(cells[j - 1])
                    if r is not None and cost[i - 1][j - 1] + r < best:
                        best, arg = cost[i - 1][j - 1] + r, ('take', j - 1)
                    cost[i][j], back[i][j] = best, arg
            i, j = m, k
            while i > 0:
                kind, pj = back[i][j]
                if kind == 'take':
                    y, x = cells[pj]
                    out.append((f'{letter}{tiles[i - 1]}', x * GRID_CM, y * GRID_CM, 'solved'))
                    i, j = i - 1, pj
                elif kind == 'skip':
                    i, j = i - 1, pj
                else:
                    j = pj
    with open(out_csv, 'w', newline='') as f:
        w = csv.writer(f)
        # Same leading columns as register_tiles output so the runtime can load it.
        w.writerow(['tile', 'dx_cm', 'dy_cm', 'dz_cm', 'rms_m', 'coverage', 'runner_up_ratio', 'source'])
        for t, dx, dy, src in sorted(out):
            w.writerow([t, dx, dy, 0, '', '', 0, src])
    counts = collections.Counter(r[3] for r in out)
    print(f'placed {len(out)} tiles: {dict(counts)}', file=sys.stderr)


if __name__ == '__main__':
    main(*sys.argv[1:4])

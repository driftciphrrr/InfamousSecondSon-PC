#!/usr/bin/env python3
"""Fill holes in a solved tile layout.

Step 1 (candidates): for every district letter, list the empty 100 m cells
inside (or one cell around) the placed area, and write a candidates file
pairing every unplaced tile of that letter with those cells:
    fill_tile_gaps.py candidates layout.csv <cache_dir> out_candidates.txt
Run tools/register_tiles with REGISTER_TILES_GRID_CM=10000 and
REGISTER_TILES_CANDIDATES=out_candidates.txt to score them.

Step 2 (assign): greedily give each empty cell to its best-scoring tile
(lowest height residual), one tile per cell, keeping only matches whose
residual is clearly better than that tile's next-best cell:
    fill_tile_gaps.py assign layout.csv scores.csv out_layout.csv
"""
from __future__ import annotations

import collections
import csv
import os
import re
import sys

GRID_CM = 10000


def read(path):
    raw = open(path, 'rb').read(2)
    enc = 'utf-16' if raw in (b'\xff\xfe', b'\xfe\xff') else 'utf-8-sig'
    return list(csv.reader(open(path, encoding=enc)))


def placed_cells(layout_rows):
    cells = {}
    for row in layout_rows[1:]:
        if len(row) >= 3 and row[1]:
            cells[row[0]] = (int(row[1]) // GRID_CM, int(row[2]) // GRID_CM)
    return cells


def candidates(layout_csv, cache_dir, out_txt):
    placed = placed_cells(read(layout_csv))
    tiles = sorted(f[:-5] for f in os.listdir(cache_dir) if re.fullmatch(r'[a-d]\d+(_[a-z])?\.xpps', f))
    lines = []
    for letter in sorted({t[0] for t in tiles}):
        mine = {t: c for t, c in placed.items() if t[0] == letter}
        if not mine:
            continue
        occupied = set(placed.values())
        xs = [c[0] for c in mine.values()]
        ys = [c[1] for c in mine.values()]
        empty = [(x, y) for x in range(min(xs) - 1, max(xs) + 2) for y in range(min(ys) - 1, max(ys) + 2)
                 if (x, y) not in occupied
                 and any((x + dx, y + dy) in occupied for dx in (-1, 0, 1) for dy in (-1, 0, 1))]
        for t in tiles:
            if t[0] == letter and t not in placed and empty:
                lines.append(t + ' ' + ' '.join(f'{x} {y}' for x, y in empty))
        print(f'{letter}: {len(mine)} placed, {len(empty)} empty cells next to them, '
              f'{sum(1 for t in tiles if t[0] == letter and t not in placed)} unplaced tiles', file=sys.stderr)
    with open(out_txt, 'w') as f:
        f.write('\n'.join(lines) + '\n')


def in_order(tile, cell, placed):
    """True when `cell` lies between the tile's numeric neighbours in
    row-major order (rows by ascending y, then ascending x)."""
    m = re.fullmatch(r'([a-d])(\d+)', tile)
    if not m:
        return False
    letter, n = m.group(1), int(m.group(2))
    nums = {}
    for t, c in placed.items():
        mt = re.fullmatch(letter + r'(\d+)', t)
        if mt:
            nums[int(mt.group(1))] = (c[1], c[0])
    before = [k for k in nums if k < n]
    after = [k for k in nums if k > n]
    key = (cell[1], cell[0])
    lo = nums[max(before)] if before else (-10**9, -10**9)
    hi = nums[min(after)] if after else (10**9, 10**9)
    return lo < key < hi


def assign(layout_csv, scores_csv, out_csv, max_rms=6.0, ratio=0.85, max_rms_ordered=20.0):
    layout = read(layout_csv)
    placed = placed_cells(layout)
    occupied = set(placed.values())
    scores = collections.defaultdict(dict)  # tile -> cell -> rms
    for row in read(scores_csv):
        if len(row) >= 5 and row[0] != 'tile' and row[1]:
            scores[row[0]][(int(row[1]) // GRID_CM, int(row[2]) // GRID_CM)] = float(row[4])
    # A tile fits its best cell when that cell is clearly better than its
    # second-best one and either the residual is small, or the cell agrees
    # with the row-major tile numbering (tall, detailed tiles match the
    # low-detail world mesh with large residuals).
    options = []
    for tile, cells in scores.items():
        ranked = sorted(cells.items(), key=lambda kv: kv[1])
        best_cell, best = ranked[0]
        second = ranked[1][1] if len(ranked) > 1 else float('inf')
        if best > ratio * second:
            continue
        if best <= max_rms or (best <= max_rms_ordered and in_order(tile, best_cell, placed)):
            options.append((best, tile, best_cell))
    options.sort()
    used_tiles, added = set(), []
    for rms, tile, cell in options:
        if tile in used_tiles or cell in occupied:
            continue
        used_tiles.add(tile)
        occupied.add(cell)
        added.append((tile, cell, rms))
    with open(out_csv, 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(layout[0])
        for row in layout[1:]:
            w.writerow(row)
        for tile, (x, y), rms in sorted(added):
            w.writerow([tile, x * GRID_CM, y * GRID_CM, 0, f'{rms:.2f}', '', 0, 'gapfill'])
    print(f'added {len(added)} tiles: ' + ', '.join(f'{t}@({x},{y}) rms {r:.1f}' for t, (x, y), r in sorted(added)),
          file=sys.stderr)


if __name__ == '__main__':
    mode = sys.argv[1]
    if mode == 'candidates':
        candidates(*sys.argv[2:5])
    elif mode == 'assign':
        assign(*sys.argv[2:5])
    else:
        sys.exit(__doc__)

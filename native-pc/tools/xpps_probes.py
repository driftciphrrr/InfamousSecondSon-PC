"""Baked ambient light probes: decoder, point location and checks.

A city tile holds one light-probe volume object (class id 0xb26a3a7156dd5cae).
At +0x80..+0xb0 it has four (u64 pointer, u32 count) lists:
  +0x80  probe positions, float3 (cm, z up)
  +0x90  27 float4 (unknown; equals the number of sh- data sections)
  +0xa0  tetrahedra, 16 bytes each: u16 probe[4], u16 neighbour[4].
         Neighbour j lies across the face opposite probe j. Hull faces are
         closed by "ghost" tetrahedra whose probe[3] is 0xffff (the point at
         infinity), as in a Delaunay mesh.
  +0xb0  pointers to the per-tetrahedron matrices (3 x float4 each), in
         1 MiB chunks of 21845 (one pointer per chunk; c37 has two).
  +0xc0  volume entry: bbox min/max (float4, cm),
         u32 real tetrahedra, u32 (unknown), 16-byte sh- asset id,
         float3 scale = 16 / extent, float3 bias = -min * scale,
         (u64 pointer, u32 4096) start-tetrahedron grid, 16 x 16 x 16 u16.

sh-world_<region>(<weather>).xpps holds, per volume, `count` probes of
7 x half4 (27 L2 SH coefficients, RGB, plus one pad).

The world vertex shaders read this through engine buffers; the per-
tetrahedron matrix they expect gives barycentrics b0..b2 = row_i . (p, 1),
b3 = 1 - b0 - b1 - b2, i.e. the inverse of the tetrahedron's affine frame.
It is not stored in the pack, so it is computed here.

    python tools/xpps_probes.py <tile.xpps> [sh pack] [mesh check]
"""
from __future__ import annotations

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_classes as xc  # noqa: E402
import xpps_pack as xp  # noqa: E402

VOLUME_CLASS = 0xb26a3a7156dd5cae
GHOST = 0xFFFF
GRID = 16
MATRICES_PER_CHUNK = 0x100000 // 48


class ProbeVolume:
    def __init__(self, pk, obj):
        raw, base = pk.raw, pk.data_start
        lists = {k: (pk.u64(obj + k), pk.u32(obj + k + 8)) for k in (0x80, 0x90, 0xa0, 0xb0)}
        p, n = lists[0x80]
        self.probes = [struct.unpack_from('<3f', raw, base + p + 12 * i) for i in range(n)]
        p, n = lists[0xa0]
        self.tets = [struct.unpack_from('<8H', raw, base + p + 16 * i) for i in range(n)]
        p, n = lists[0x90]
        self.hull_normals = [struct.unpack_from('<3f', raw, base + p + 12 * i) for i in range(n)]
        # +0xb0 -> one pointer per 1 MiB chunk of stored per-tetrahedron matrices.
        p, n = lists[0xb0]
        self.matrix_chunks = [pk.u64(p + 8 * i) for i in range(n)]
        self.matrices = self.matrix_chunks[0]
        e = obj + 0xc0
        f = struct.unpack_from('<8f', raw, base + e)
        self.min, self.max = f[:3], f[4:7]
        self.real, self.other = struct.unpack_from('<II', raw, base + e + 0x20)
        self.sh_id = raw[base + e + 0x28:base + e + 0x38].hex()
        self.scale = struct.unpack_from('<3f', raw, base + e + 0x40)
        self.bias = struct.unpack_from('<3f', raw, base + e + 0x50)
        gp, gn = pk.u64(e + 0x60), pk.u32(e + 0x68)
        self.grid = struct.unpack_from(f'<{gn}H', raw, base + gp)
        per = MATRICES_PER_CHUNK
        self.stored = [[struct.unpack_from('<4f', raw, base + self.matrix_chunks[i // per] + 48 * (i % per) + 16 * k)
                        for k in range(3)] for i in range(len(self.tets))]
        self.rows = [self._rows(t) for t in self.tets]

    def _rows(self, t):
        """Three float4 rows with b_i = row_i . (p, 1) for a real tetrahedron."""
        if GHOST in t[:4]:
            return None
        p0, p1, p2, p3 = (self.probes[k] for k in t[:4])
        # p = p3 + sum_i b_i (p_i - p3)  ->  b = M^-1 (p - p3)
        cols = [[a - b for a, b in zip(q, p3)] for q in (p0, p1, p2)]
        m = [[cols[c][r] for c in range(3)] for r in range(3)]
        inv = _inverse3(m)
        if inv is None:
            return None
        return [inv[i] + [-sum(inv[i][k] * p3[k] for k in range(3))] for i in range(3)]

    def barycentric(self, ti, p):
        r = self.rows[ti]
        b = [r[i][0] * p[0] + r[i][1] * p[1] + r[i][2] * p[2] + r[i][3] for i in range(3)]
        return b + [1.0 - b[0] - b[1] - b[2]]

    def start(self, p):
        c = [min(GRID - 1, max(0, int(p[k] * self.scale[k] + self.bias[k]))) for k in range(3)]
        return self.grid[(c[2] * GRID + c[1]) * GRID + c[0]], c

    def locate(self, p, limit=4096):
        """Walk from the grid's start tetrahedron to the one containing p.
        Returns (tetrahedron, steps); a ghost tetrahedron means p is outside
        the hull."""
        t, _ = self.start(p)
        for step in range(limit):
            if self.rows[t] is None:
                return t, step
            b = self.barycentric(t, p)
            j = min(range(4), key=lambda k: b[k])
            if b[j] >= -1e-6:
                return t, step
            t = self.tets[t][4 + j]
        return None, limit


def _inverse3(m):
    a, b, c = m[0]
    d, e, f = m[1]
    g, h, i = m[2]
    det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g)
    if abs(det) < 1e-12:
        return None
    s = 1.0 / det
    return [[(e * i - f * h) * s, (c * h - b * i) * s, (b * f - c * e) * s],
            [(f * g - d * i) * s, (a * i - c * g) * s, (c * d - a * f) * s],
            [(d * h - e * g) * s, (b * g - a * h) * s, (a * e - b * d) * s]]


def find_volumes(pk):
    return [ProbeVolume(pk, off) for off, cid in xc.pack_objects(pk).items() if cid == VOLUME_CLASS]


def sh_objects(pk):
    """sh- pack: 16-byte asset id -> (data offset, probe count). Each object
    is {u64 0, u64 data pointer, u64 probe count, 16-byte id, u64 (unknown)}
    followed directly by the data: per probe 7 x half4 (28 values; the
    shaders read all seven half4s)."""
    out = {}
    for site in pk.reloc_groups.get(0, []):
        if site < 8 or site + 0x28 > pk.data_size or pk.u64(site - 8) != 0:
            continue
        ptr, n = pk.u64(site), pk.u64(site + 8)
        if 0 < n < 1 << 20 and ptr == site + 0x28:
            out[pk.raw[pk.data_start + site + 0x10:pk.data_start + site + 0x20].hex()] = (ptr, n)
    return out


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    pk = xp.load(argv[1])
    vols = find_volumes(pk)
    print(f'{len(vols)} probe volume(s)')
    for v in vols:
        real = sum(r is not None for r in v.rows)
        print(f'  {len(v.probes)} probes, {len(v.tets)} tetrahedra ({real} real)')
        bad = 0
        for ti, t in enumerate(v.tets):
            if v.rows[ti] is None:
                continue
            for j in range(4):
                b = v.barycentric(ti, v.probes[t[j]])
                bad += any(abs(b[k] - (k == j)) > 1e-3 for k in range(4))
        print(f'  rows reproduce corners: {real * 4 - bad}/{real * 4}')
        # Compare as barycentrics at the corners (coefficients alone are ill-scaled).
        diff = 0.0
        for ti, t in enumerate(v.tets):
            if v.rows[ti] is None:
                continue
            for j in range(4):
                p = v.probes[t[j]]
                for r, s in zip(v.rows[ti], v.stored[ti]):
                    diff = max(diff, abs(sum(a * b for a, b in zip(r, (*p, 1))) - sum(a * b for a, b in zip(s, (*p, 1)))))
        print(f'  stored matrices at {[hex(c) for c in v.matrix_chunks]}: max barycentric difference to computed {diff:.2e}')
        print(f'  bbox {v.min} .. {v.max} real={v.real} other={v.other} sh={v.sh_id}')
        print(f'  hull normals: {len(v.hull_normals)}')
        # Does each grid cell's start tetrahedron contain the cell centre?
        inside = steps = 0
        for z in range(GRID):
            for y in range(GRID):
                for x in range(GRID):
                    c = [((q + 0.5) - v.bias[k]) / v.scale[k] for k, q in enumerate((x, y, z))]
                    t, n = v.locate(c)
                    inside += t == v.grid[(z * GRID + y) * GRID + x]
                    steps += n
        print(f'  grid start == tetrahedron containing cell centre: {inside}/{GRID ** 3}, '
              f'mean walk {steps / GRID ** 3:.2f} steps')
    if len(argv) > 2 and vols:
        sp = xp.load(argv[2])
        objs = sh_objects(sp)
        hit = objs.get(vols[0].sh_id)
        print(f'  sh data: {hit and (hex(hit[0]), hit[1])} of {len(objs)} objects')
        if hit:
            h = struct.unpack_from('<28e', sp.raw, sp.data_start + hit[0])
            print('  probe 0 values', [round(x, 4) for x in h])
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

"""Deferred lights placed by a pack's root instance table.

A light is a 0xf0-byte block in render data (section type 0) that a draw
slot points at, like a mesh record. The scene pass (0x58d2c0) sends draw
entries with flag bit 0 to 0x19a4d0, which places the block with the
instance matrix (x joint) and calls 0x16c430 to build the CS records.
Block fields read by 0x16c430:
  +0x38 float3 offset (instance space), +0x44 radius scale (x 1.00005)
  +0x74 type (1 point, 2 spot, 3 box), +0x78 G-buffer flag select
  +0x7c / +0x88 sRGB colour (second set unless the global 0xefadbc is set)
  +0x94 intensity I (2^(I - 10)), +0x98 / +0x9c spot cosines
  +0xa4 spot near cut, +0xa8 / +0xac falloff start / end, +0xb0 radius
  scale, +0xb4 source size, +0xb8..+0xc0 box extents
  +0xc4 / +0xc8 view-distance fade start / end
  +0xd0 diffuse on, +0xd1 specular on

    python tools/xpps_lights.py <pack.xpps> [-v]
"""
from __future__ import annotations

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_pack as xp  # noqa: E402

TYPES = {1: 'point', 2: 'spot', 3: 'box'}


def is_light(pk, o: int) -> bool:
    if o + 0xf0 > pk.data_size:
        return False
    sec = pk.section_at(o)
    if sec is None or sec.type != 0:
        return False
    kind = pk.u32(o + 0x74)
    f = lambda k: struct.unpack_from('<f', pk.raw, pk.data_start + o + k)[0]  # noqa: E731
    colours = [f(0x7c + 4 * k) for k in range(6)]
    return kind in TYPES and all(0 <= c <= 1 for c in colours) and f(0xc4) < f(0xc8)


def read_light(pk, o: int) -> dict:
    f = lambda k: struct.unpack_from('<f', pk.raw, pk.data_start + o + k)[0]  # noqa: E731
    return {
        'offset': o, 'type': pk.u32(o + 0x74), 'select': pk.u32(o + 0x78),
        'pos': (f(0x38), f(0x3c), f(0x40)), 'scale': f(0x44),
        'colour': (f(0x7c), f(0x80), f(0x84)), 'colour2': (f(0x88), f(0x8c), f(0x90)),
        'intensity': f(0x94), 'cos': (f(0x98), f(0x9c)), 'angle': f(0xa0), 'near': f(0xa4),
        'radius': (f(0xa8), f(0xac)), 'radius_scale': f(0xb0), 'size': f(0xb4),
        'box': (f(0xb8), f(0xbc), f(0xc0)), 'fade': (f(0xc4), f(0xc8)),
        'diffuse': pk.raw[pk.data_start + o + 0xd0], 'specular': pk.raw[pk.data_start + o + 0xd1],
        'header': pk.u32(o + 0x18),
    }


def node_lights(pk, node, world=None):
    """Lights in one model node's tables: [(3x4 matrix, flags, w1, light)].
    The matrix is world x joint (world defaults to identity)."""
    t = node + 0x78
    inst_p, inst_n = pk.u64(t), pk.u64(t + 8)
    mat_p, mat_n = pk.u64(t + 0x10), pk.u64(t + 0x18)
    draw_p, draw_n = pk.u64(t + 0x20), pk.u64(t + 0x28)
    if not (0 < inst_n < 1 << 20 and 0 < mat_n < 1 << 20 and 0 < draw_n < 1 << 20):
        return []
    if max(inst_p + 8 * inst_n, mat_p + 48 * mat_n, draw_p + 8 * draw_n) > pk.data_size:
        return []
    out = []
    for i in range(inst_n):
        w0, w1 = struct.unpack_from('<II', pk.raw, pk.data_start + inst_p + 8 * i)
        m, slot = w0 >> 16, (w1 & 0xFFFF) >> 2
        if m >= mat_n or slot >= draw_n:
            return []
        target = pk.u64(draw_p + 8 * slot)
        if not is_light(pk, target):
            continue
        mat = struct.unpack_from('<12f', pk.raw, pk.data_start + mat_p + 48 * m)
        if world is not None:
            j = [list(mat[4 * r:4 * r + 4]) for r in range(3)]
            mat = tuple(sum(world[r][k] * j[k][c] for k in range(3)) + (world[r][3] if c == 3 else 0.0)
                        for r in range(3) for c in range(4))
        out.append((mat, w0 & 0xFFFF, w1, read_light(pk, target)))
    return out


def find_lights(pk):
    """[(3x4 matrix, instance word 0 low half, w1, light dict)] for the root
    instance table and every model the scene graph places (xpps_scene)."""
    import xpps_scene as xs
    anchor = pk.u64(0x8)
    node = next((o for o in range(0x10, min(pk.sections[0].size, 0x1000), 8)
                 if pk.u64(o) == anchor and pk.u32(o + 8) == 0x0100FFFF), None)
    if node is None:
        return []
    out = node_lights(pk, node)
    for _, _, obj, world in xs.placements(pk):
        n = xs.model_node(pk, obj)
        if n is not None and n != node:
            out += node_lights(pk, n, world)
    return out


def main(argv):
    pk = xp.load(argv[1])
    lights = find_lights(pk)
    print(f'{len(lights)} lights')
    for mat, flags, w1, L in lights:
        p = L['pos']
        world = tuple(mat[4 * k] * p[0] + mat[4 * k + 1] * p[1] + mat[4 * k + 2] * p[2] + mat[4 * k + 3]
                      for k in range(3))
        print(f"{L['offset']:#08x} {TYPES[L['type']]:5} flags {flags:04x} w1 {w1:08x} at "
              f"({world[0]:.0f}, {world[1]:.0f}, {world[2]:.0f}) I {L['intensity']:.2f} "
              f"r {L['radius'][0]:.0f}..{L['radius'][1]:.0f} x{L['radius_scale']:.4g} "
              f"cos {L['cos'][0]:.3f}/{L['cos'][1]:.3f} c {tuple(round(c, 3) for c in L['colour'])} "
              f"c2 {tuple(round(c, 3) for c in L['colour2'])} sel {L['select']} d/s {L['diffuse']}/{L['specular']}")
        if '-v' in argv:
            print('     ', {k: v for k, v in L.items() if k not in ('offset',)})


if __name__ == '__main__':
    main(sys.argv)

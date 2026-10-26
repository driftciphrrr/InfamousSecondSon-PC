"""Scene graph of a pack: which objects are placed where.

The type-14 section starts with (ptr, count) pairs at +0x10:
  [0] 0x20-byte entities: u64 handle, u64 object id, u16 parent entity,
      u16 first / end placement, u16, u32 flags, u32.
  [1] 0x48-byte placements: u64 handle, i16 entity, i16 parent placement,
      i16, i16, u32 0xff, float3 position (+0x14), quaternion x y z w
      (+0x20), float3 scale (+0x30).
A handle is a slot in the type-6 handle table; its value is the object's
data offset - 0x10 (the object id sits at data +0x08). Handle 0 names an
object in another pack by id. Placements are relative to their parent:
world = parent x T R S. An object with a model node (data +0x20, u32
0x0100ffff at node +8) has instance / joint / draw-slot tables at node
+0x78, drawn like the root table with world x joint.

    python tools/xpps_scene.py <pack.xpps> [eboot.bin]
"""
from __future__ import annotations

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_pack as xp  # noqa: E402

Mat = list  # 3 rows of 4 floats


def _mul(a: Mat, b: Mat) -> Mat:
    return [[sum(a[i][k] * b[k][j] for k in range(3)) + (a[i][3] if j == 3 else 0.0) for j in range(4)]
            for i in range(3)]


def _trs(p, q, s) -> Mat:
    x, y, z, w = q
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    return [[r[i][0] * s[0], r[i][1] * s[1], r[i][2] * s[2], p[i]] for i in range(3)]


def placements(pk):
    """[(index, handle, object data offset or None, world 3x4)]."""
    graph = next((s for s in pk.sections if s.type == 14), None)
    if graph is None:
        return []
    pl_p, pl_n = pk.u64(graph.offset + 0x20), pk.u64(graph.offset + 0x28)
    raw = []
    for i in range(pl_n):
        o = pl_p + 0x48 * i
        f = lambda k, n: struct.unpack_from(f'<{n}f', pk.raw, pk.data_start + o + k)  # noqa: E731
        parent = struct.unpack_from('<h', pk.raw, pk.data_start + o + 0xa)[0]
        raw.append((pk.u64(o), parent, _trs(f(0x14, 3), f(0x20, 4), f(0x30, 3))))
    world = {}

    def resolve(i, depth=0):
        if i not in world:
            handle, parent, local = raw[i]
            ok = 0 <= parent < pl_n and depth < 64
            world[i] = _mul(resolve(parent, depth + 1), local) if ok else local
        return world[i]

    out = []
    for i, (handle, _, _) in enumerate(raw):
        obj = pk.u64(handle) + 0x10 if handle else None
        out.append((i, handle, obj, resolve(i)))
    return out


def model_node(pk, obj):
    """Node offset when the object carries a model node, else None."""
    if obj is None or obj + 0x20 + 0xa8 > pk.data_size:
        return None
    node = obj + 0x20
    return node if pk.u32(node + 8) == 0x0100FFFF else None


def main(argv):
    pk = xp.load(argv[1])
    names, cid = {}, {}
    if len(argv) > 2:
        import xpps_classes as xc
        exe = xc.Executable(argv[2])
        names, cid = xc.class_registry(exe), xc.pack_objects(pk)
    pls = placements(pk)
    print(f'{len(pls)} placements')
    for i, handle, obj, w in pls:
        cls = names.get(cid.get(obj), '') if obj is not None else ''
        node = model_node(pk, obj)
        print(f'{i:4} obj {obj:#08x} {cls:24} at ({w[0][3]:.0f}, {w[1][3]:.0f}, {w[2][3]:.0f})'
              f'{"  model" if node else ""}' if obj is not None else f'{i:4} external')


if __name__ == '__main__':
    main(sys.argv)

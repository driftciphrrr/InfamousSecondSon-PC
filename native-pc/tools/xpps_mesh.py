#!/usr/bin/env python3
"""Decode draw records from a KCAP/.xpps resource and export them as OBJ.

Draw records are located structurally, not by fixed offsets: a record's
stream-array pointer (ILNK kind 0) targets a run of GCN vertex-buffer
descriptors (V#) whose base addresses are relocated through ILNK kind 2.

Observed record layout (offsets relative to record start):
  +0x00  16-byte hash
  +0x10  u64 pointer (kind 0) to a shared object (material/shader binding)
  +0x18  u16 triangle count, u16 unknown
  +0x20  f32[3] bbox min, f32[3] bbox max
  +0x58  u64 index-buffer data offset (kind 3), u16 indices
  +0x60  u64 pointer (kind 0) to the V# array
  +0x68  u32 index count (== 3 * triangle count)
  +0x70  u32 stream count
V# (16 bytes): u32 base, u32 (stride << 16 | base_hi), u32 num_records,
u32 dst_sel/num_format/data_format, as in AMD GCN buffer resources.

The dump is only read; OBJ output goes to the path you choose. Do not commit
exported geometry: it is derived from game content.
"""
from __future__ import annotations

import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_pack  # noqa: E402

DFMT = {1: '8', 2: '16', 3: '8_8', 4: '32', 5: '16_16', 6: '10_11_11', 7: '11_11_10',
        8: '10_10_10_2', 9: '2_10_10_10', 10: '8_8_8_8', 11: '32_32', 12: '16_16_16_16',
        13: '32_32_32', 14: '32_32_32_32'}
NFMT = {0: 'unorm', 1: 'snorm', 2: 'uscaled', 3: 'sscaled', 4: 'uint', 5: 'sint',
        6: 'snorm_ogl', 7: 'float'}


class Stream:
    def __init__(self, raw: bytes):
        self.base, w1, self.count, w3 = struct.unpack('<4I', raw)
        self.base |= (w1 & 0xFFF) << 32
        self.stride = (w1 >> 16) & 0x3FFF
        self.dst_sel = [(w3 >> (3 * i)) & 7 for i in range(4)]
        self.nfmt = (w3 >> 12) & 7
        self.dfmt = (w3 >> 15) & 0xF

    def fmt(self):
        return f'{DFMT.get(self.dfmt, self.dfmt)}/{NFMT[self.nfmt]}'

    def components(self):
        return sum(1 for s in self.dst_sel if s >= 4)


class DrawRecord:
    def __init__(self, pk, off):
        self.off = off
        self.tris, self.unk = struct.unpack_from('<HH', pk.raw, pk.data_start + off + 0x18)
        f = struct.unpack_from('<6f', pk.raw, pk.data_start + off + 0x20)
        self.bmin, self.bmax = f[:3], f[3:]
        # Dequantization: local = normalized * scale + offset (centimetres).
        g = struct.unpack_from('<4f', pk.raw, pk.data_start + off + 0x38)
        self.offset, self.scale = g[:3], g[3]
        self.ib = pk.u64(off + 0x58)
        self.vsharp_ptr = pk.u64(off + 0x60)
        self.index_count = pk.u32(off + 0x68)
        self.nstreams = pk.u32(off + 0x70)
        self.streams = [Stream(bytes(pk.data[self.vsharp_ptr + 16 * i:self.vsharp_ptr + 16 * i + 16]))
                        for i in range(self.nstreams)]


def find_records(pk):
    kind2 = set(pk.reloc_groups.get(2, []))
    kind3 = set(pk.reloc_groups.get(3, []))
    out = []
    for site in pk.reloc_groups.get(0, []):
        if site < 0x60 or site + 8 > pk.data_size:
            continue
        tgt = pk.u64(site)
        if tgt in kind2 and (site - 8) in kind3:
            rec = DrawRecord(pk, site - 0x60)
            if rec.index_count == 3 * rec.tris and rec.nstreams:
                out.append(rec)
    out.sort(key=lambda r: r.off)
    return out


def decode_positions(pk, rec):
    s = rec.streams[0]
    if (s.dfmt, s.nfmt) != (12, 6):
        raise ValueError(f'unsupported position stream {s.fmt()}')
    # Positions are snorm16: raw / 32768 reproduces the record's bbox exactly;
    # local = normalized * scale + offset. W is a +/-1 tangent sign.
    out = []
    for i in range(s.count):
        n = struct.unpack_from('<3h', pk.raw, pk.data_start + s.base + i * s.stride)
        out.append(tuple(c / 32768.0 * rec.scale + o for c, o in zip(n, rec.offset)))
    return out


def find_instances(pk):
    """Instance table of a model root. The root node lives in section 0 where
    the u64 at data+0x08 reappears followed by u32 0x0100ffff; at node+0x78
    are (ptr,count) pairs for 8-byte instances, 3x4 matrices, and draw-slot
    pointers. Instance: u16 flags, u16 matrix, u16 (slot << 2 | 1), u16 key.
    Returns [(matrix 3x4 tuple, flags, record)] for slots that resolve to
    records in this pack. flags != 0 marks joint-driven instances."""
    recs = {r.off: r for r in find_records(pk)}
    anchor = pk.u64(0x8)
    node = None
    for o in range(0x10, min(pk.sections[0].size, 0x1000), 8):
        if pk.u64(o) == anchor and pk.u32(o + 8) == 0x0100FFFF:
            node = o
            break
    if node is None:
        return []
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
        m, flags, slot = w0 >> 16, w0 & 0xFFFF, (w1 & 0xFFFF) >> 2
        if m >= mat_n or slot >= draw_n:
            return []
        r = recs.get(pk.u64(draw_p + 8 * slot))
        if r:
            mat = struct.unpack_from('<12f', pk.raw, pk.data_start + mat_p + 48 * m)
            out.append((mat, flags, r))
    return out


def transform(mat, p):
    return tuple(mat[4 * k] * p[0] + mat[4 * k + 1] * p[1] + mat[4 * k + 2] * p[2] + mat[4 * k + 3] for k in range(3))


def half(h):
    return struct.unpack('<e', struct.pack('<H', h))[0]


def decode_uv_stream(pk, rec):
    for s in rec.streams[1:]:
        if (s.dfmt, s.nfmt) == (5, 7) and s.count == rec.streams[0].count:
            return [struct.unpack_from('<2e', pk.raw, pk.data_start + s.base + i * s.stride)
                    for i in range(s.count)]
    return None


def decode_indices(pk, rec):
    return struct.unpack_from(f'<{rec.index_count}H', pk.raw, pk.data_start + rec.ib)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('xpps')
    ap.add_argument('--obj', help='write all valid draw records to this OBJ path')
    ap.add_argument('--max-records', type=int, default=0, help='limit records exported (0 = all)')
    args = ap.parse_args()

    pk = xpps_pack.load(args.xpps)
    recs = find_records(pk)
    print(f'{os.path.basename(args.xpps)}: {len(recs)} draw records')
    ok = []
    for r in recs:
        vc = r.streams[0].count
        idx = decode_indices(pk, r)
        mx = max(idx) if idx else -1
        valid = mx < vc
        fmts = ' '.join(f'[{s.stride}:{s.fmt()}]' for s in r.streams)
        print(f'  rec 0x{r.off:06x} tris={r.tris:5d} verts={vc:5d} maxidx={mx:5d} '
              f'{"OK " if valid else "BAD"} {fmts}')
        # Position-only records (e.g. an 8-vertex box) look like occlusion or
        # bounds proxies rather than visible surfaces; skip them in exports.
        if valid and r.nstreams > 1:
            ok.append(r)

    if args.obj:
        if args.max_records:
            ok = ok[:args.max_records]
        base = 1
        with open(args.obj, 'w') as f:
            f.write(f'# decoded from {os.path.basename(args.xpps)} by xpps_mesh.py\n')
            for r in ok:
                verts = decode_positions(pk, r)
                uvs = decode_uv_stream(pk, r)
                idx = decode_indices(pk, r)
                f.write(f'o rec_{r.off:06x}\n')
                for v in verts:
                    f.write(f'v {v[0]:.6f} {v[1]:.6f} {v[2]:.6f}\n')
                if uvs:
                    for u in uvs:
                        f.write(f'vt {u[0]:.6f} {1.0 - u[1]:.6f}\n')
                for t in range(0, len(idx), 3):
                    a, b, c = (base + idx[t + k] for k in range(3))
                    if uvs:
                        f.write(f'f {a}/{a} {b}/{b} {c}/{c}\n')
                    else:
                        f.write(f'f {a} {b} {c}\n')
                base += len(verts)
        print(f'wrote {len(ok)} records to {args.obj}')


if __name__ == '__main__':
    main()

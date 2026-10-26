"""Backward slice of a GCN shader: the instructions that feed one export
(e.g. the vertex position, target 12). Used to reverse what engine data a
shader reads for a given output. Straight-line approximation: branches are
ignored, every write is assumed to execute.

    python tools/gcn_slice.py <pack.xpps> <code data offset hex> [export target]
"""
from __future__ import annotations

import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import gcn_disasm as g  # noqa: E402


def _regs(i):
    """(reads, writes) as sets of ('v'|'s', index)."""
    f, e = i.fields, i.encoding
    reads, writes = set(), set()

    def src(code, width=1):
        if code is None:
            return
        if code >= 256:
            reads.update(('v', code - 256 + k) for k in range(width))
        elif code < 104:
            reads.update(('s', code + k) for k in range(width))
        elif code in (106, 107):
            reads.add(('s', 'vcc'))
        elif code == 124:
            reads.add(('s', 'm0'))

    if e in ('VOP1', 'VOP2', 'VOPC'):
        src(f.get('src0'))
        if 'vsrc1' in f:
            reads.add(('v', f['vsrc1']))
        if e != 'VOPC':
            writes.add(('v', f['vdst']))
            if i.name in ('v_mac_f32', 'v_mac_legacy_f32'):
                reads.add(('v', f['vdst']))
            if i.name == 'v_cndmask_b32':
                reads.add(('s', 'vcc'))
        else:
            writes.add(('s', 'vcc'))
    elif e == 'VOP3':
        for k in ('src0', 'src1', 'src2'):
            src(f.get(k))
        if i.name.startswith('v_cmp'):
            writes.add(('s', f['vdst']))
        else:
            writes.add(('v', f['vdst']))
            if i.name in ('v_mac_f32', 'v_mac_legacy_f32'):
                reads.add(('v', f['vdst']))
    elif e in ('SOP1', 'SOP2', 'SOPK'):
        for k in ('ssrc0', 'ssrc1'):
            src(f.get(k), 2 if i.name.endswith('_b64') else 1)
        writes.update(('s', f['sdst'] + k) for k in range(2 if i.name.endswith('_b64') else 1))
    elif e == 'SMRD':
        n = {'dword': 1, 'dwordx2': 2, 'dwordx4': 4, 'dwordx8': 8, 'dwordx16': 16}.get(i.name.split('_')[-1], 0)
        reads.update(('s', f['sbase'] + k) for k in range(4 if 'buffer' in i.name else 2))
        writes.update(('s', f['sdst'] + k) for k in range(n))
    elif e in ('MUBUF', 'MTBUF'):
        n = 4 if 'xyzw' in i.name or 'x4' in i.name else 3 if ('xyz' in i.name or 'x3' in i.name) else \
            2 if ('xy' in i.name or 'x2' in i.name) else 1
        reads.add(('v', f['vaddr']))
        reads.update(('s', f['srsrc'] + k) for k in range(4))
        src(f.get('soffset'))
        if 'load' in i.name:
            writes.update(('v', f['vdata'] + k) for k in range(n))
    elif e == 'MIMG':
        reads.update(('v', f['vaddr'] + k) for k in range(4))
        n = bin(f['dmask']).count('1')
        writes.update(('v', f['vdata'] + k) for k in range(n))
    elif e == 'VINTRP':
        writes.add(('v', f['vdst']))
    return reads, writes


def slice_export(ins, target=12):
    exp = next(k for k, i in enumerate(ins) if i.encoding == 'EXP' and i.fields['tgt'] == target)
    need = {('v', r) for r in ins[exp].fields['vsrc']}
    keep = [exp]
    for k in range(exp - 1, -1, -1):
        reads, writes = _regs(ins[k])
        if writes & need:
            keep.append(k)
            need -= writes
            need |= reads
    return sorted(keep), need


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    import xpps_pack as xp
    pk = xp.load(argv[1])
    off = int(argv[2], 16)
    raw, ds = pk.raw, pk.data_start
    foot = raw.find(b'OrbShdr', ds + off)
    length = struct.unpack_from('<I', raw, foot + 8)[0] >> 8
    end = raw.rfind(struct.pack('<I', 0xBF810000), 0, foot) + 4
    ins = g.decode(raw[end - length:end])
    keep, inputs = slice_export(ins, int(argv[3]) if len(argv) > 3 else 12)
    for k in keep:
        print(f'{ins[k].offset:5x}: {ins[k].text()}')
    print('; live-in:', sorted(inputs, key=str))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

"""Forward taint of a GCN shader: which inputs reach which outputs.

Every texture read is labelled by its API slot (t<slot>.<component>) and
every constant-buffer field by slot and byte offset (cb<slot>+<off>);
labels propagate through ALU, LDS and buffer traffic to the sinks:
colour/position exports (exp<target>), image stores (uav<slot>) and buffer
stores (buf<slot>). Straight-line approximation (branches ignored, every
write assumed to execute), so results over-approximate. Used to match the
G-buffer a pixel shader writes with what the lighting pass reads.

    python tools/gcn_taint.py <pack.xpps> --compute <n>       (n-th compute shader, as gcn_to_hlsl)
    python tools/gcn_taint.py <cache dir> --material <pack> <material hex>
"""
from __future__ import annotations

import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import gcn_slice as gs  # noqa: E402


def taint(ins, usage, uses=None, max_uses=4):
    """Returns {sink: set(labels)}. With `uses` (a label prefix such as
    'cb0+'), also fills uses[label] with the first instructions that read a
    register carrying exactly that label."""
    ext = next((u.location for u in usage if u.type == 0x1b), None)
    by_loc = {u.location: u for u in usage}
    prov = {}  # sgpr -> location of the descriptor dword it holds

    def loc_of(sgpr):
        return prov.get(sgpr, sgpr if sgpr < 16 else None)

    def slot_of(sgpr, kinds):
        u = by_loc.get(loc_of(sgpr))
        return u.slot if u is not None and u.type in kinds else None

    vt = collections.defaultdict(frozenset)  # vgpr -> labels
    st = collections.defaultdict(frozenset)  # sgpr -> labels (cb values)
    lds = frozenset()
    sinks = collections.defaultdict(set)
    for i in ins:
        f, e, n = i.fields, i.encoding, i.name
        if e == 'SMRD':
            cnt = {'dword': 1, 'dwordx2': 2, 'dwordx4': 4, 'dwordx8': 8, 'dwordx16': 16}.get(n.split('_')[-1], 0)
            if 'buffer' in n:
                slot = slot_of(f['sbase'], (2, 0))
                for k in range(cnt):
                    st[f['sdst'] + k] = frozenset(
                        {f'cb{slot}+{4 * (f["offset"] + k)}' if f['imm'] else f'cb{slot}+dyn'})
            else:
                for k in range(cnt):
                    if f['imm'] and f['sbase'] == ext:
                        prov[f['sdst'] + k] = 16 + f['offset'] + k
                    else:
                        prov.pop(f['sdst'] + k, None)
                    st[f['sdst'] + k] = frozenset()
            continue
        if e == 'SOP1' and n in ('s_mov_b32', 's_mov_b64'):
            w = 2 if n.endswith('64') else 1
            for k in range(w):
                src = f['ssrc0'] + k if f['ssrc0'] < 104 else None
                if src is not None and loc_of(src) is not None:
                    prov[f['sdst'] + k] = loc_of(src)
                st[f['sdst'] + k] = st[src] if src is not None else frozenset()
            continue
        reads, writes = gs._regs(i)
        sets = [vt[r] if t == 'v' else st[r] for t, r in reads if r not in ('vcc', 'm0')]
        src = frozenset().union(*sets)
        if uses is not None:
            for s in sets:
                if len(s) == 1:
                    (label,) = s
                    if label.startswith(uses[None]) and len(uses.setdefault(label, [])) < max_uses:
                        uses[label].append(f'{i.offset:5x}: {i.text()}')
        if e == 'MIMG':
            slot = slot_of(f['srsrc'], (0, 4))
            if 'store' in n:
                sinks[f'uav{slot}'] |= {l for k in range(4) for l in vt[f['vdata'] + k]}
                continue
            comps = [c for c in range(4) if f['dmask'] >> c & 1]
            for k, c in enumerate(comps):
                vt[f['vdata'] + k] = frozenset({f't{slot}.{"xyzw"[c]}'})
            continue
        if e in ('MUBUF', 'MTBUF'):
            slot = slot_of(f['srsrc'], (0, 4, 2))
            if 'store' in n or 'atomic' in n:
                cnt = 4 if 'x4' in n or 'xyzw' in n else 1
                sinks[f'buf{slot}'] |= {l for k in range(cnt) for l in vt[f['vdata'] + k]}
            for t, r in writes:
                vt[r] = frozenset({f'buf{slot}'}) | src
            continue
        if e == 'DS':
            if 'read' in n or 'rtn' in n:
                vt[f['vdst']] = lds | vt[f['addr']]
                if 'read2' in n or 'b64' in n:
                    vt[f['vdst'] + 1] = vt[f['vdst']]
            if 'write' in n or 'add' in n or 'min' in n or 'max' in n:
                lds = lds | vt[f['data0']]
            continue
        if e == 'VINTRP':  # pixel shader inputs from the vertex shader
            vt[f['vdst']] = frozenset({f'in{f["attr"]}.{"xyzw"[f["chan"]]}'})
            continue
        if e == 'EXP':
            # Per component; a compressed export packs xy in the first
            # source and zw in the second.
            comps = (('xy', 'zw') if f['compr'] else 'xyzw')
            for v, c in zip(f['vsrc'], comps):
                if f['en'] >> ('xyzw'.index(c[0])) & 1:
                    sinks[f'exp{f["tgt"]}.{c}'] |= set(vt[v])
            continue
        for t, r in writes:
            if t == 'v':
                vt[r] = src
            elif r not in ('vcc', 'm0'):
                st[r] = src
    return sinks


def summarise(sinks, prefix='t'):
    for sink in sorted(sinks):
        labels = sinks[sink]
        groups = collections.defaultdict(set)
        for l in labels:
            head, _, comp = l.partition('.')
            groups[head].add(comp)
        parts = [h + ('.' + ''.join(sorted(c)) if any(c) else '') for h, c in sorted(groups.items())]
        print(f'{sink}: {" ".join(parts)}')


def main(argv):
    import gcn_disasm as g
    import xpps_material as mt
    import xpps_pack as xp
    if '--compute' in argv:
        import gcn_to_hlsl as tr
        path, n = argv[1], int(argv[argv.index('--compute') + 1])
        shaders, raw = tr.stage_shaders(path, 'compute/other')
        infos = tr.shader_infos(raw, path)
        shaders = [(sh, c) for sh, c in shaders if 'compute' in infos.get(sh.code_start, {})]
        sh, code = shaders[n]
        pk = xp.load(path)
        site = next(s for s in pk.reloc_groups[4] if pk.section_at(s).type == 12 and
                    (pk.u64(s) & 0xFFFFFFFFFF) + pk.data_start == sh.code_start)
        words = struct.unpack_from('<48I', raw, pk.data_start + site + 8)
        uses = {None: argv[argv.index('--uses') + 1]} if '--uses' in argv else None
        sinks = taint(g.decode(code), mt.parse_usage(words, 6, 48), uses)
        if uses is None:
            summarise(sinks)
            return 0
        del uses[None]
        key = lambda l: int(l.split('+')[1]) if l.split('+')[1].isdigit() else 1 << 30
        for label in sorted(uses, key=key):
            print(label)
            for t in uses[label]:
                print('    ', t)
        return 0
    if '--material' in argv:
        import build_shader_cache as bc
        cache = argv[1]
        k = argv.index('--material')
        pk = xp.load(os.path.join(cache, argv[k + 1]))
        ref = mt.material_shader(pk, int(argv[k + 2], 16), mt.xlnk_imports(pk), mt.Library(cache))
        stages = mt.object_stages(ref)
        _, usage = bc.stage_info(ref.pack, stages[1], 'pixel')
        summarise(taint(g.decode(bc.code_of(ref.pack, stages[1].code)), usage))
        return 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))

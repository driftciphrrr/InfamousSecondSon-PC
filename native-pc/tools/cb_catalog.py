"""Catalogue of engine constant-buffer fields read by the game's shaders.

For a constant-buffer API slot (default cb0, the engine's per-frame data),
lists every byte offset any shader reads, with the read width and which
stages use it. Covers the main-pass VS/PS of every material in the given
packs plus the compute shaders of all_shaders.xpps. The point is to name
each field from how shaders use it (matrices, camera position, ...).

    python tools/cb_catalog.py <cache dir> <pack.xpps>... [--slot N]
"""
from __future__ import annotations

import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import build_shader_cache as bc  # noqa: E402
import gcn_disasm as g  # noqa: E402
import xpps_material as mt  # noqa: E402
import xpps_mesh as xm  # noqa: E402
import xpps_pack as xp  # noqa: E402
import xpps_shader as xs  # noqa: E402

WIDTH = {'dword': 1, 'dwordx2': 2, 'dwordx4': 4, 'dwordx8': 8, 'dwordx16': 16}


def cb_reads(code: bytes, usage, slot: int):
    """(byte offset, dwords) read from constant buffer `slot`."""
    loc = next((u.location for u in usage if u.type == 2 and u.slot == slot), None)
    if loc is None:
        return []
    ext = next((u.location for u in usage if u.type == 0x1b), None)
    holds = set()          # SGPR bases currently holding the cb V#
    if loc < 16:
        holds.add(loc)
    out = []
    for i in g.decode(code):
        f = i.fields
        if i.encoding == 'SMRD' and 'buffer' not in i.name and ext is not None and f['sbase'] == ext:
            if 16 + f['offset'] == loc and f['imm']:
                holds.add(f['sdst'])
        elif i.encoding == 'SMRD' and 'buffer' in i.name and f['sbase'] in holds:
            if f['imm']:
                out.append((f['offset'] * 4, WIDTH[i.name.split('_')[-1]]))
            else:
                out.append((-1, WIDTH[i.name.split('_')[-1]]))  # dynamic offset
        elif i.encoding == 'SOP1' and i.name == 's_mov_b64' and f['ssrc0'] in holds:
            holds.add(f['sdst'])
    return out


def main(argv):
    args = argv[1:]
    slot = 0
    if '--slot' in args:
        i = args.index('--slot')
        slot = int(args[i + 1])
        del args[i:i + 2]
    if len(args) < 2:
        print(__doc__)
        return 2
    cache, packs = args[0], args[1:]
    fields = collections.defaultdict(lambda: collections.Counter())
    seen = set()
    lib = mt.Library(cache)

    def record(code, usage, stage):
        key = (code[:64], len(code))
        if key in seen:
            return
        seen.add(key)
        for off, n in cb_reads(code, usage, slot):
            fields[(off, n)][stage] += 1

    for name in packs:
        pk = xp.load(os.path.join(cache, name))
        imp = mt.xlnk_imports(pk)
        for m in sorted({pk.u64(r.off + 0x10) for r in xm.find_records(pk)}):
            ref = mt.material_shader(pk, m, imp, lib)
            st = mt.object_stages(ref) if ref else []
            if len(st) < 2:
                continue
            for k, stage in ((0, 'vertex'), (1, 'pixel')):
                _, usage = bc.stage_info(ref.pack, st[k], stage)
                record(bc.code_of(ref.pack, st[k].code), usage, stage[0])
    path = os.path.join(cache, 'all_shaders.xpps')
    pk = xp.load(path)
    sites = {(pk.u64(s) & 0xFFFFFFFFFF): s for s in pk.reloc_groups.get(4, [])}
    for sh, ins, err in xs.analyse(path, pk.raw):
        site = sites.get(sh.code_start - pk.data_start)
        if err or site is None or pk.section_at(site).type != 12:
            continue
        words = struct.unpack_from('<48I', pk.raw, pk.data_start + site + 8)
        record(pk.raw[sh.code_start:sh.code_end], mt.parse_usage(words, 6, 48), 'compute')
    print(f'cb{slot} reads (byte offset, dwords): stages v=vertex p=pixel c=compute shader counts')
    for (off, n), stages in sorted(fields.items()):
        where = ' '.join(f'{s}:{c}' for s, c in sorted(stages.items()))
        print(f'  {"dynamic" if off < 0 else f"+{off:4d} (0x{off:03x})"}  x{n:<2}  {where}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

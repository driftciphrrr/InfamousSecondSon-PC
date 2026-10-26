"""Materials -> shader objects -> passes -> resource usage, for .xpps packs.

Material (draw record +0x10):
  +0x18 u64 name hash
  +0x20 u64 shader object (+0x10 into a type-0x0B section); filled by an
        ILNK relocation when local, else imported through XLNK
  +0x28 u64 -> +0x50 (the constant-buffer V#)
  +0x30 u64 texture binding list (0x30-byte entries: u64 name hash, ..., u32 slot at +0x18)
  +0x38 u32 texture count
  +0x50 V#: material constant buffer (float4 records)
XLNK chunk: 'XLNK', u32 size, 8 bytes, u32 16, u32 0, u32 count, u32 0, then
  count x {16-byte asset id, u64 patch site}.
Export table (a type-13 section of library packs such as core_common.sprig):
  u64 bucket array, u64 bucket count; buckets {u64 entries, u64 count};
  entries 32 bytes {u32 hash, 16-byte asset id, u32 0, u64 target}.
Shader object: kind-4 code pointers, each followed by that stage's GPU
registers and its input usage table. Usage entries are (type, API slot,
location, flags) bytes; location < 16 is a user SGPR, otherwise a dword
offset in the extended user-data table (type 0x1b gives its pointer SGPR).
Types seen: 0 texture (8 dwords) or buffer (4), 1 sampler (4), 2 constant buffer (4),
4 writable texture (flags 3) or buffer (flags 0),
0x1b extended-table pointer, 0x17 vertex-buffer table pointer.

    python tools/xpps_material.py <cache dir> <pack.xpps>
"""
from __future__ import annotations

import collections
import os
import struct
import sys
from dataclasses import dataclass, field

sys.path.insert(0, os.path.dirname(__file__))
import xpps_pack as xp  # noqa: E402

LIBRARIES = ('core_common.sprig.xpps', 'core_seaport.sprig.xpps', 'core_village.sprig.xpps',
             'all_shaders.xpps')


@dataclass
class Usage:
    type: int
    slot: int
    location: int   # user SGPR (< 16) or dword offset in the extended table
    flags: int


@dataclass
class Stage:
    code_site: int            # data offset of the kind-4 code pointer
    code: int                 # data offset of the code
    registers: tuple
    usage: list = field(default_factory=list)
    semantics: list = field(default_factory=list)


@dataclass
class ShaderRef:
    pack: object              # xpps_pack.Pack holding the shader object
    obj: int                  # data offset (pointer target, object + 0x10)


def xlnk_imports(pk) -> dict:
    """Patch site -> 16-byte asset id."""
    out = {}
    for tag, off, size in pk.chunks:
        if tag != 'XLNK':
            continue
        count = struct.unpack_from('<I', pk.raw, off + 0x18)[0]
        for i in range(count):
            e = off + 0x20 + 24 * i
            out[struct.unpack_from('<Q', pk.raw, e + 16)[0]] = pk.raw[e:e + 16]
    return out


def exports(pk) -> dict:
    """16-byte asset id -> data offset, from export hash tables (type 13)."""
    out = {}
    k0 = set(pk.reloc_groups.get(0, []))
    for s in pk.sections:
        if s.type != 13 or s.offset not in k0:
            continue
        buckets, nb = pk.u64(s.offset), pk.u64(s.offset + 8)
        if nb > 1 << 20:
            continue
        for b in range(nb):
            ent, cnt = pk.u64(buckets + 16 * b), pk.u64(buckets + 16 * b + 8)
            if cnt == 0 or cnt > 4096:
                continue
            for i in range(cnt):
                e = ent + 32 * i
                aid = bytes(pk.data[e + 4:e + 20])
                out[aid] = pk.u64(e + 24)
    return out


class Library:
    """Export tables of the shared packs (loaded lazily)."""

    def __init__(self, cache: str):
        self.cache = cache
        self.packs = {}
        self.index = None

    def load(self):
        if self.index is not None:
            return
        self.index = {}
        for name in LIBRARIES:
            path = os.path.join(self.cache, name)
            if not os.path.exists(path):
                continue
            pk = xp.load(path)
            self.packs[name] = pk
            for aid, target in exports(pk).items():
                self.index.setdefault(aid, (pk, target))

    def resolve(self, aid: bytes):
        self.load()
        return self.index.get(aid)


def material_shader(pk, mat: int, imports: dict, lib: Library):
    site = mat + 0x20
    if site in set(pk.reloc_groups.get(0, [])) or pk.u64(site):
        return ShaderRef(pk, pk.u64(site))
    aid = imports.get(site)
    if aid is None:
        return None
    hit = lib.resolve(aid)
    return ShaderRef(hit[0], hit[1]) if hit else None


def object_stages(ref: ShaderRef) -> list:
    """All code pointers in the shader object, in order, with registers and
    usage tables."""
    pk = ref.pack
    sec = pk.section_at(ref.obj)
    sites = sorted(s for s in pk.reloc_groups.get(4, []) if sec.offset <= s < sec.offset + sec.size)
    out = []
    for k, s in enumerate(sites):
        end = sites[k + 1] if k + 1 < len(sites) else sec.offset + sec.size
        words = struct.unpack_from(f'<{(end - s - 8) // 4}I', pk.raw, pk.data_start + s + 8)
        out.append(Stage(s, pk.u64(s) & 0xFFFFFFFFFF, tuple(words[:12])))
    return out


def parse_usage(words, start: int, limit: int) -> list:
    out = []
    for w in words[start:limit]:
        t, slot, loc, flags = w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF, w >> 24
        if t not in (0x00, 0x01, 0x02, 0x04, 0x17, 0x1b) or flags > 3:
            break
        out.append(Usage(t, slot, loc, flags))
    return out


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    import xpps_mesh as xm
    cache = argv[1]
    pk = xp.load(os.path.join(cache, argv[2]))
    lib = Library(cache)
    imports = xlnk_imports(pk)
    recs = xm.find_records(pk)
    mats = sorted({pk.u64(r.off + 0x10) for r in recs})
    found = collections.Counter()
    for m in mats:
        ref = material_shader(pk, m, imports, lib)
        if ref is None:
            found['unresolved'] += 1
            continue
        found['local' if ref.pack is pk else 'imported'] += 1
    print(f'{len(mats)} materials: {dict(found)}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

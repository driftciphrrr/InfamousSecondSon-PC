"""Names the object classes of a pack, using the game's own class registry.

Every pack has a 'CID ' chunk: u32 tag, u32 size, u32 count, u32 0, then
count x {u64 object data offset, u64 class id}. The executable (eboot.bin,
a plaintext fake-signed SELF) holds a sorted table {u64 class id, u64 class
index} and an array of class-name pointers indexed by that value, e.g.
LIGHT_DATA, AMBIENT_SOUND_DATA, VEHICLE_DATA. Names are only read from the
user's own executable, never stored in the repository.

    python tools/xpps_classes.py <eboot.bin> <pack.xpps> [class name]
"""
from __future__ import annotations

import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import xpps_pack as xp  # noqa: E402


class Executable:
    """Minimal fSELF reader: virtual address -> file offset for LOAD segments."""

    def __init__(self, path: str):
        self.raw = open(path, 'rb').read()
        eb = self.raw
        nseg = struct.unpack_from('<H', eb, 0x18)[0]
        segs = [struct.unpack_from('<QQQQ', eb, 0x20 + 32 * i) for i in range(nseg)]
        elf = 0x20 + 32 * nseg
        if eb[elf:elf + 4] != b'\x7fELF':
            raise ValueError('not a plaintext fake-signed SELF')
        phoff = struct.unpack_from('<Q', eb, elf + 0x20)[0]
        phnum = struct.unpack_from('<H', eb, elf + 0x38)[0]
        data_at = {(flags >> 20) & 0xFFF: off for flags, off, _, _ in segs}
        self.loads = []
        self.dynlib = self.dynamic = None  # (SELF file offset, ELF offset)
        for i in range(phnum):
            ptype, _, eoff, vaddr, _, filesz, _, _ = struct.unpack_from('<IIQQQQQQ', eb, elf + phoff + 56 * i)
            if ptype in (1, 0x61000010) and i in data_at:  # PT_LOAD, PT_SCE_RELRO
                self.loads.append((vaddr, filesz, data_at[i]))
            elif ptype == 0x61000000 and i in data_at:  # PT_SCE_DYNLIBDATA
                self.dynlib = (data_at[i], eoff)
            elif ptype == 2:  # PT_DYNAMIC (stored inside DYNLIBDATA)
                self.dynamic = (eoff, filesz)
        self._relocs = None

    def relocations(self) -> dict:
        """vaddr -> value for the R_X86_64_RELATIVE relocations (base 0):
        the pointers the loader writes into vtables and data tables."""
        if self._relocs is None:
            eb = self.raw
            self._relocs = {}
            base_file, base_elf = self.dynlib
            dyn = base_file + self.dynamic[0] - base_elf
            tags = {}
            for k in range(self.dynamic[1] // 16):
                tag, val = struct.unpack_from('<QQ', eb, dyn + 16 * k)
                tags[tag] = val
            rela, size = tags.get(0x6100002f), tags.get(0x61000031, 0)  # DT_SCE_RELA, DT_SCE_RELASZ
            for k in range(size // 24):
                off, info, addend = struct.unpack_from('<QQq', eb, base_file + rela + 24 * k)
                if info & 0xFFFFFFFF == 8:  # R_X86_64_RELATIVE
                    self._relocs[off] = addend
        return self._relocs

    def ptr(self, va: int):
        """Pointer at va after relocation (falls back to the stored value)."""
        r = self.relocations()
        if va in r:
            return r[va]
        fo = self.file_of(va)
        return struct.unpack_from('<Q', self.raw, fo)[0] if fo is not None else None

    def file_of(self, va: int):
        for vaddr, size, off in self.loads:
            if vaddr <= va < vaddr + size:
                return off + va - vaddr
        return None

    def vaddr_of(self, fo: int):
        for vaddr, size, off in self.loads:
            if off <= fo < off + size:
                return vaddr + fo - off
        return None

    def cstr(self, va: int):
        if va < 0x1000:  # null (va 0 would read the ELF interpreter path)
            return None
        fo = self.file_of(va)
        if fo is None:
            return None
        end = self.raw.find(b'\0', fo, fo + 200)
        s = self.raw[fo:end]
        return s.decode() if s and all(32 <= c < 127 for c in s) else None


def class_registry(exe: Executable) -> dict:
    """class id -> class name."""
    names, index = _registry(exe)
    return {h: names[i] for h, i in index.items() if i < len(names)}


def class_indices(exe: Executable) -> dict:
    """class id -> class index (as used by the per-class tables)."""
    return _registry(exe)[1]


def _registry(exe: Executable):
    eb = exe.raw
    # The name array: the run of string pointers containing "SLightData"'s
    # sibling enum names (e.g. LIGHT_DATA); found via the 'BASIC' entry.
    start = None
    for m in range(0, len(eb) - 8, 8):
        v = struct.unpack_from('<Q', eb, m)[0]
        if 0x1000 < v < 0x2000000 and exe.cstr(v) == 'BASIC':
            start = m
            while exe.cstr(struct.unpack_from('<Q', eb, start - 8)[0]):
                start -= 8
            break
    names = []
    o = start
    while o is not None:
        s = exe.cstr(struct.unpack_from('<Q', eb, o)[0])
        if not s:
            break
        names.append(s)
        o += 8
    # The sorted {id, index} table: the strictly increasing run of 16-byte
    # pairs with the most indices that fit the name array (some entries hold
    # out-of-range markers such as 0x7ffffffe).
    best = (0, 0, 0)
    run_start, valid, prev, o = 0, 0, None, 0
    while o + 16 <= len(eb):
        h, idx = struct.unpack_from('<QQ', eb, o)
        if prev is None or h <= prev:
            if valid > best[0]:
                best = (valid, run_start, o)
            run_start, valid = o, 0
        valid += idx < len(names)
        prev = h
        o += 16
    if valid > best[0]:
        best = (valid, run_start, o)
    _, lo, hi = best
    index = {}
    for p in range(lo, hi, 16):
        h, idx = struct.unpack_from('<QQ', eb, p)
        if idx < len(names):
            index[h] = idx
    return names, index


def pack_objects(pk) -> dict:
    """object data offset -> class id, from the CID chunk."""
    for tag, off, size in pk.chunks:
        if tag == 'CID ':
            n = struct.unpack_from('<I', pk.raw, off + 8)[0]
            return dict(struct.unpack_from('<QQ', pk.raw, off + 16 + 16 * i) for i in range(n))
    return {}


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    exe = Executable(argv[1])
    reg = class_registry(exe)
    pk = xp.load(argv[2])
    objs = pack_objects(pk)
    counts = collections.Counter(objs.values())
    if len(argv) > 3:
        want = argv[3]
        for off, cid in sorted(objs.items()):
            if reg.get(cid) == want:
                print(f'{off:x}')
        return 0
    print(f'{len(reg)} registered classes; {len(objs)} objects in pack')
    for cid, c in counts.most_common():
        print(f'  {c:5d}  {reg.get(cid, "?"):40s} {cid:016x}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

"""Serialised property assignments in a pack (SPLP chunk), e.g. the
per-weather TIME_OF_DAY_PARAMS values.

Executable side (eboot.bin; names are read from your executable, never
stored in the repository):
- Every class has a property table: at 0xd057a0 + 16 * class index,
  {u32 count, u64 pointer to a sorted array of descriptor pointers}. The
  loader looks properties up by hash (0x4cfcb0, binary search).
- Descriptor (= 0x60-byte record + 0x10): +0x00 u64 name hash, +0x08 u32
  kind, +0x0c u32 type/flags, +0x18 field offset in the runtime object,
  +0x20 setter (0 = plain store), +0x50 name pointer (verified against the setters:
  0x26c5a0 'color', 0x2e3e50 'HDR_BRIGHTNESS', 0x5abb10 'EULER_DEGREES').

Pack side: the SPLP chunk (loader 0x30b1c0) starts with {u32 n0, u32 n1,
u32 n2}; table 0 has n0 entries {u32 site, u32 0, u64 class id, u64
property hash}. At load each site gets the descriptor's field offset
(site + 4) and a resolved opcode byte. The instruction at the site is
{u8 op (0x0e / 0x14), u8, u16 type, u32 offset, payload}; its value
precedes it (4 bytes, or 8 when the op word is 8-aligned, e.g. ids).

world_seaport.xpps holds the time_of_day lists: one block per weather
(dismal, hdr_night, sunset_candy, prototype_001, blustery, early_morning
in section 69 - order proven by the weather-entry ids the blocks
reference - and hazy_sunset in section 156).

    python tools/xpps_script.py <eboot.bin> <pack.xpps> [property,...]
"""
from __future__ import annotations

import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_classes as xc  # noqa: E402
import xpps_pack as xp  # noqa: E402

PROPERTY_TABLES = 0xd057a0  # per-class {count, descriptor array} (this executable)


def class_properties(exe: xc.Executable, index: int) -> dict:
    """property hash -> (name, field offset, setter) for one class."""
    fo = exe.file_of(PROPERTY_TABLES + 16 * index)
    count = struct.unpack_from('<i', exe.raw, fo)[0]
    array = exe.ptr(PROPERTY_TABLES + 16 * index + 8)
    out = {}
    for i in range(max(count, 0)):
        desc = exe.ptr(array + 8 * i)
        if not desc:
            continue
        dfo = exe.file_of(desc)
        h = struct.unpack_from('<Q', exe.raw, dfo)[0]
        name = exe.cstr(exe.ptr(desc + 0x50) or 0)  # the name pointer follows the descriptor
        off = struct.unpack_from('<Q', exe.raw, dfo + 0x18)[0]
        out[h] = (name, off, exe.ptr(desc + 0x20))
    return out


def assignments(exe: xc.Executable, pk):
    """[(site, class name, property name, field offset, value bytes)]."""
    names, index = xc._registry(exe)
    tables = {}
    o = next(off for tag, off, _ in pk.chunks if tag == 'SPLP')
    n0 = struct.unpack_from('<I', pk.raw, o + 8)[0]
    out = []
    for i in range(n0):
        site, _, cid, h = struct.unpack_from('<IIQQ', pk.raw, o + 0x18 + 24 * i)
        ci = index.get(cid)
        if ci is None:
            continue
        if ci not in tables:
            tables[ci] = class_properties(exe, ci)
        name, off, _ = tables[ci].get(h, (f'?{h:016x}', -1, 0))
        # Executor 0x1b3950: the 16-byte target reference sits at
        # align8(site + 0xf); the value expression follows it. A constant
        # expression is the raw value itself (verified by emulation).
        op = pk.raw[pk.data_start + site]
        # op 0x14 (setter call): 16-byte setter payload at align8(site + 4)
        # first, then the target reference, then the expression.
        expr = ((site + 0xb) & ~7) + 0x20 if op == 0x14 else ((site + 0xf) & ~7) + 0x10
        val = pk.raw[pk.data_start + expr:pk.data_start + expr + 16]
        out.append((site, names[ci], name, off, val))
    return sorted(out)


def value(expr: bytes) -> str:
    """First word of a value expression, as float or small int; the rest
    (vector components, references such as local 0xa1) as hex."""
    f, = struct.unpack_from('<f', expr)
    i, = struct.unpack_from('<i', expr)
    head = str(i) if abs(i) < 1 << 16 and i != 0 else f'{f:.6g}'
    rest = struct.unpack_from('<3f', expr, 4)
    tail = ', '.join(f'{x:.6g}' for x in rest if 1e-6 < abs(x) < 1e7)
    return head + (f'  ({tail})' if tail else '')


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    exe = xc.Executable(argv[1])
    pk = xp.load(argv[2])
    want = set(argv[3].split(',')) if len(argv) > 3 else None
    by_section = collections.defaultdict(list)
    for site, cls, name, off, val in assignments(exe, pk):
        if cls != 'TIME_OF_DAY_PARAMS' and want is None:
            continue
        sec = pk.section_at(site)
        by_section[sec.index if sec else -1].append((site, cls, name, off, val))
    for si, rows in sorted(by_section.items()):
        print(f'== section {si}: {len(rows)} assignments')
        for site, cls, name, off, val in rows:
            if want is None or name in want or name == 'LOCAL':
                print(f'  {site:8x}  {cls:20s} {name:34s} +{off:<5x} {value(val)}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

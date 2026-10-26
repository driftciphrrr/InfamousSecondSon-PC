#!/usr/bin/env python3
"""Read-only parser for the KCAP ("PACK") container used by .xpps resources.

Observed layout (all little-endian):

  0x00  'KCAP'
  0x04  u16 version (13)       0x06 u16 resource family
  0x18  u32 header size (0x98) 0x1c u32 directory size (bytes after header)
  0x28  u32 data start         0x2c u32 data size  (start + size == file size)
  0x78  16-byte content hash
  0x98  directory: u32 pool count @0xa0, u32 section count @0xb0, pool records
        (24 bytes each, from 0xc0) and the section table (12 bytes each) which
        ends exactly at the data start.

Section record: u32 size, u32 offset (relative to data start), u16 alignment,
u16 type. Sections tile the data block contiguously. Pool record type 0x12 with
0x100 alignment is a large, GPU-aligned block; the final section (type 2) holds
'KNLI'/' DIC'/' DNE' chunks (ILNK/CID/END when read as big-endian tags).

The ILNK chunk lists relocation sites as u16 values in 4-byte units. Values
with the top two bits set (0xC000 | page) select a 128 KiB page; pointers are
then stored at data offsets ((page << 15) | value) * 4 and hold u64 data
offsets. This module only reads the file; it never writes or extracts assets.
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass, field


@dataclass
class Section:
    index: int
    size: int
    offset: int
    align: int
    type: int


@dataclass
class Pack:
    path: str
    raw: bytes
    family: int
    data_start: int
    data_size: int
    pools: list = field(default_factory=list)
    sections: list = field(default_factory=list)
    reloc_groups: dict = field(default_factory=dict)  # kind -> [data offsets]
    chunks: list = field(default_factory=list)  # (tag, file offset, size)

    @property
    def data(self) -> memoryview:
        return memoryview(self.raw)[self.data_start:self.data_start + self.data_size]

    def u32(self, off: int) -> int:
        return struct.unpack_from('<I', self.raw, self.data_start + off)[0]

    def u64(self, off: int) -> int:
        return struct.unpack_from('<Q', self.raw, self.data_start + off)[0]

    def section_at(self, off: int):
        for s in self.sections:
            if s.offset <= off < s.offset + s.size:
                return s
        return None


def _decode_sites(words):
    sites, page = [], 0
    for w in words:
        if w & 0xC000 == 0xC000:
            page = w & 0x3FFF
            continue
        # Site words stay below 0x8000; each page spans 0x8000 dwords.
        sites.append(((page << 15) | w) * 4)
    return sites


def load(path: str) -> Pack:
    with open(path, 'rb') as f:
        raw = f.read()
    if raw[:4] != b'KCAP':
        raise ValueError(f'{path}: not a KCAP container')
    family = struct.unpack_from('<H', raw, 6)[0]
    data_start, data_size = struct.unpack_from('<II', raw, 0x28)
    if data_start + data_size != len(raw):
        raise ValueError(f'{path}: data block does not end at file end')
    pk = Pack(path, raw, family, data_start, data_size)
    if data_size == 0:
        return pk
    npools = struct.unpack_from('<I', raw, 0xa0)[0]
    nsec = struct.unpack_from('<I', raw, 0xb0)[0]
    for i in range(npools):
        tag, size, off = struct.unpack_from('<III', raw, 0xc8 + i * 0x28)
        pk.pools.append((tag & 0xFF, size, off))
    # The section table is followed by a 16-byte trailer before the data block.
    tab = data_start - 0x10 - nsec * 12
    for i in range(nsec):
        size, off, align, typ = struct.unpack_from('<IIHH', raw, tab + i * 12)
        pk.sections.append(Section(i, size, off, align, typ))
    _parse_link_section(pk)
    return pk


def _parse_link_section(pk: Pack):
    # Link data lives in type-2 sections; large packs use several, each a
    # separate chunk stream ending in END. Runtime-only sections (e.g. type
    # 9) may share an offset with them and extend past the file end.
    raw = pk.raw
    for sec in (s for s in pk.sections if s.type == 2):
        pos = pk.data_start + sec.offset
        end = pos + sec.size
        while pos + 8 <= end:
            tag = raw[pos:pos + 4]
            size = struct.unpack_from('<I', raw, pos + 4)[0]
            pk.chunks.append((tag[::-1].decode('ascii', 'replace'), pos, size))
            if tag == b' DNE':
                break
            if tag == b'KNLI':
                # u32 group count, then (u32 kind, u32 count) per group, then
                # each group's u16 site stream in order.
                ngroups = struct.unpack_from('<I', raw, pos + 8)[0]
                groups = [struct.unpack_from('<II', raw, pos + 12 + 8 * i) for i in range(ngroups)]
                wpos = pos + 12 + 8 * ngroups
                for kind, count in groups:
                    words = struct.unpack_from(f'<{count}H', raw, wpos)
                    wpos += 2 * count
                    pk.reloc_groups.setdefault(kind, []).extend(_decode_sites(words))
            pos += 8 + size


def main(argv):
    for path in argv[1:]:
        pk = load(path)
        print(f'{path}: family={pk.family} data=0x{pk.data_start:x}+0x{pk.data_size:x}')
        for p in pk.pools:
            print(f'  pool type=0x{p[0]:02x} size=0x{p[1]:x} off=0x{p[2]:x}')
        for s in pk.sections:
            print(f'  sec {s.index:3d} type=0x{s.type:02x} align=0x{s.align:x} off=0x{s.offset:07x} size=0x{s.size:x}')
        for tag, off, size in pk.chunks:
            print(f'  chunk {tag} @0x{off:x} size=0x{size:x}')
        for kind, sites in pk.reloc_groups.items():
            bad = [s for s in sites if s + 8 > pk.data_size]
            print(f'  reloc kind {kind}: {len(sites)} sites, {len(bad)} out of range')
            if kind == 0:
                tgt_bad = sum(1 for s in sites if s + 8 <= pk.data_size and pk.u64(s) >= pk.data_size)
                print(f'    targets outside data: {tgt_bad}')


if __name__ == '__main__':
    main(sys.argv)

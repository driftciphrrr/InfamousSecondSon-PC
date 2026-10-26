"""Finds the game's compiled GPU shaders inside .xpps packs and decodes them.

Each shader is GCN machine code ending in s_endpgm, followed by its input
usage table and an "OrbShdr" footer (version, type, code length in bytes,
usage-table position and slot count, hashes). Code starts `length` bytes
before the end of s_endpgm.

    python tools/xpps_shader.py <pack.xpps>                 summary + decode check
    python tools/xpps_shader.py <pack.xpps> --dump <index>  disassemble one shader
    python tools/xpps_shader.py <cache dir> --survey        whole-dump statistics
"""
from __future__ import annotations

import collections
import glob
import os
import struct
import sys
from dataclasses import dataclass

sys.path.insert(0, os.path.dirname(__file__))
import gcn_disasm  # noqa: E402

ENDPGM = struct.pack('<I', 0xBF810000)


@dataclass
class Shader:
    footer: int        # file offset of "OrbShdr"
    code_start: int    # file offset
    length: int        # bytes, through s_endpgm
    version: int
    type: int          # footer type field (4 bits)
    usage: list        # raw 4-byte input usage slots
    hash0: int
    hash1: int

    @property
    def code_end(self) -> int:
        return self.code_start + self.length


def find_shaders(raw: bytes) -> list[Shader]:
    out = []
    i = -1
    while True:
        i = raw.find(b'OrbShdr', i + 1)
        if i < 0:
            return out
        word = struct.unpack_from('<I', raw, i + 8)[0]
        length = word >> 8
        end = raw.rfind(ENDPGM, max(0, i - 4096), i)
        if end < 0 or length == 0:
            continue
        end += 4
        usage_dw, slots = raw[i + 12], raw[i + 13]
        # The usage table sits usage_dw dwords... before the footer; keep the
        # raw slots that immediately precede the footer's 4-dword prefix.
        table_end = i - 4 * usage_dw
        usage = [raw[table_end - 4 * (slots - k): table_end - 4 * (slots - k) + 4] for k in range(slots)]
        hash0, hash1 = struct.unpack_from('<II', raw, i + 16)
        out.append(Shader(i, end - length, length, raw[i + 7], (word >> 2) & 0xF, usage, hash0, hash1))


def stage_of(instructions) -> str:
    """Pipeline stage from what the shader exports (PS: colour/depth, VS:
    position/params) or uses (CS: no exports)."""
    targets = {ins.fields['tgt'] for ins in instructions if ins.encoding == 'EXP'}
    if any(t <= 9 for t in targets):
        return 'pixel'
    if any(12 <= t <= 15 for t in targets):
        return 'vertex'
    if any(32 <= t <= 63 for t in targets):
        return 'vertex(param-only)'
    if any(ins.encoding == 'VINTRP' for ins in instructions):
        return 'pixel'
    return 'compute/other'


def analyse(path: str, raw: bytes | None = None):
    if raw is None:
        with open(path, 'rb') as f:
            raw = f.read()
    results = []
    for sh in find_shaders(raw):
        code = raw[sh.code_start:sh.code_end]
        try:
            ins = gcn_disasm.decode(code)
            ok = ins and ins[-1].name == 's_endpgm' and sum(x.size for x in ins) == sh.length
            err = None if ok else 'did not end exactly at s_endpgm'
        except gcn_disasm.DecodeError as e:
            ins, err = [], str(e)
        results.append((sh, ins, err))
    return results


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    if '--survey' in argv:
        ops = collections.Counter()
        stages = collections.Counter()
        unique = {}
        errors = collections.Counter()
        files = sorted(glob.glob(os.path.join(argv[1], '*.xpps')))
        for n, path in enumerate(files):
            with open(path, 'rb') as f:
                raw = f.read()
            if b'OrbShdr' not in raw:
                continue
            for sh, ins, err in analyse(path, raw):
                key = (sh.hash0, sh.hash1, sh.length)
                if key in unique:
                    continue
                unique[key] = os.path.basename(path)
                if err:
                    errors[err.split(' at ')[0]] += 1
                    continue
                stages[stage_of(ins)] += 1
                ops.update(i.name for i in ins)
            if n % 50 == 0:
                print(f'  {n}/{len(files)} files, {len(unique)} unique shaders', file=sys.stderr)
        print(f'unique shaders: {len(unique)}')
        print('stages:', dict(stages))
        print('decode errors:', dict(errors) or 'none')
        print(f'distinct opcodes: {len(ops)}')
        for name, count in ops.most_common():
            print(f'  {name:28s} {count}')
        return 0
    results = analyse(argv[1])
    if '--dump' in argv:
        sh, ins, err = results[int(argv[argv.index('--dump') + 1])]
        print(f'; code 0x{sh.code_start:x} len {sh.length} type {sh.type} stage {stage_of(ins)} '
              f'usage {[u.hex() for u in sh.usage]}')
        for i in ins:
            print(f'{i.offset:6x}: {i.text()}')
        if err:
            print('; ERROR', err)
        return 0
    stages = collections.Counter()
    bad = 0
    for sh, ins, err in results:
        if err:
            bad += 1
            if bad <= 5:
                print(f'0x{sh.code_start:x}: {err}')
        else:
            stages[stage_of(ins)] += 1
    print(f'{len(results)} shaders, {len(results) - bad} decoded cleanly; stages {dict(stages)}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

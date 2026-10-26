"""Rough disassembler for sprig bytecode (the game's script VM).

Instruction lengths follow the interpreter 0x1aeae0: 4-byte opcodes, some
with 8-aligned payloads. Names are provisional (RESEARCH_NOTES "Traffic
signals"). Only the opcodes met so far are named.

    python tools/sprig_disasm.py <pack.xpps> <start hex> <end hex>
"""
import sys, struct
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xpps_pack as xp

def a8(x): return (x + 7) & ~7
def a4(x): return (x + 3) & ~3

NAMES = {0: 'nop', 1: 'lit', 2: 'lit8', 3: 'ldvar?', 4: 'ldconst?', 5: 'st5', 6: 'st6', 7: 'st7', 8: 'frame8', 9: 'frame9',
         0xa: 'popframe', 0xc: 'op0c', 0xd: 'drop/ref', 0xe: 'getprop_e', 0xf: 'getprop_f', 0x10: 'setprop',
         0x11: 'callvirt11', 0x12: 'getvirt12', 0x13: 'gethandler', 0x14: 'op14', 0x15: 'op15', 0x16: 'op16', 0x17: 'op17',
         0x18: 'op18', 0x19: 'op19', 0x1a: 'op1a', 0x1b: 'native_obj', 0x1c: 'script_obj', 0x1d: 'call_method', 0x1e: 'native_self', 0x1f: 'script_self',
         0x20: 'pop', 0x21: 'push', 0x22: 'swap?', 0x23: 'zero', 0x24: 'call24', 0x25: 'pushself', 0x26: 'ret', 0x27: 'jnz_local',
         0x28: 'jmp', 0x29: 'jz', 0x2a: 'jz_keep', 0x2b: 'jnz', 0xae: 'switch',0x58: 'ieq', 0x59: 'ine', 0x5a: 'qeq', 0x5b: 'qne', 0x76: 'not', 0xa1: 'end'}

def length(pk, pc):
    b = pk.raw[pk.data_start + pc: pk.data_start + pc + 4]
    op = b[0]
    n = pc + 4
    if op == 1:
        al = b[2] or 1
        return a4(((n + al - 1) & -al) + b[1])
    if op in (3, 5, 6, 7): return pc + 8
    if op == 4: return a4(pc + 8 + b[2] + b[1])
    if op in (8, 9): return a8(n) + (0xc if op == 8 else 8)
    if op in (0xb, 0x96, 0x97, 0x98, 0x9a, 0xa7, 0xa8, 0xad): return a8(n) + 8
    if op in (0xe, 0xf, 0x10): return a8(pc + 8) + 16
    if op in (0x11, 0x12, 0x13, 0x8b, 0x9f): return a8(n) + 8
    if op in (0x14, 0x15, 0x17, 0x19, 0x1a): return a8(a8(n) + 16) + 16
    if op in (0x16, 0x18, 0xa3, 0xa5): return a8(pc + 8) + 16
    if op in (0x1d, 0x9b, 0xa0): return a8(n) + 16
    if op in (0x1b, 0x1c, 0x1e, 0x1f): return a8(n) + 16
    if op in (0xa4, 0xa6): return a8(n) + 32
    if op == 0xae:  # switch: i32 count, (count - 1) x {u64 case, s16 jump}, s16 default
        p = a4(n)
        cases = struct.unpack_from('<i', pk.raw, pk.data_start + p)[0]
        p += 4
        for _ in range(max(0, cases - 1)): p = ((a8(p) + 8 + 1) & ~1) + 2
        return a4(((p + 1) & ~1) + 2)
    if op in (0x94, 0x95): return ((pc + 5) & ~1) + 0xc + (0 if op == 0x94 else 0)
    return n

def dis(pk, start, end):
    pc = start
    while pc < end:
        b = pk.raw[pk.data_start + pc: pk.data_start + pc + 4]
        op = b[0]
        nx = length(pk, pc)
        extra = ''
        if op in (0x1b, 0x1c, 0x1e, 0x1f, 0x1d, 0x11, 0x12, 0x13, 0x9f, 0xa0, 0x9b):
            p = a8(pc + 4)
            extra = ' ' + ' '.join(f'{pk.u64(p + 8 * k):016x}' for k in range((nx - p) // 8))
        elif op == 1:
            al = b[2] or 1; p = (pc + 4 + al - 1) & -al
            extra = ' ' + pk.raw[pk.data_start + p: pk.data_start + p + b[1]].hex()
        elif op in (0x27, 0x28, 0x29, 0x2a, 0x2b):
            off = struct.unpack_from('<h', b, 2)[0]
            extra = f' -> {pc + 4 + ((off // 4) - 1) * 4:#x}' if off >= 0 else f' -> {pc + 4 + (int(off / 4) - 1) * 4:#x}'
        print(f'{pc:#08x}  {b.hex()}  {NAMES.get(op, hex(op)):12}{extra}')
        pc = nx

if __name__ == '__main__':
    pk = xp.load(sys.argv[1])
    dis(pk, int(sys.argv[2], 16), int(sys.argv[3], 16))



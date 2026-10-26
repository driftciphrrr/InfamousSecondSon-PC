"""Translates the game's compiled GCN pixel shaders to HLSL (Shader Model 5).

Model: one HLSL invocation is one GCN lane. VGPRs are `uint` locals; SGPRs
are `uint` locals holding uniform values; 64-bit lane masks (EXEC, VCC,
SGPR pairs written by compares/saveexec) become per-lane `bool`s. Branches
are structured with per-block reach flags (any forward CFG) and `for` loops
for back edges. EXEC-only branches are skipping optimisations on the GPU
and are not needed: masked lanes keep their registers.

Descriptors (T#, S#, V#) are tracked symbolically back to where they were
loaded from (a user SGPR, or a table at a byte offset), so each texture,
sampler and buffer becomes a named HLSL binding with a manifest key. The
runtime binds the same data the game would bind there. Raw table/constant
memory is exposed as ByteAddressBuffers with the same offsets.

Output is generated from the user's game files and must not be committed.

    python tools/gcn_to_hlsl.py <pack.xpps> <shader index> [out.hlsl]
    python tools/gcn_to_hlsl.py <pack.xpps> --check [max]   translate + compile all PS
    add --vertex for vertex shaders
"""
from __future__ import annotations

import ctypes
import json
import os
import re
import struct
import sys
from dataclasses import dataclass, field

sys.path.insert(0, os.path.dirname(__file__))
import gcn_disasm as g  # noqa: E402

F_INLINE = {240: '0.5f', 241: '-0.5f', 242: '1.0f', 243: '-1.0f', 244: '2.0f', 245: '-2.0f', 246: '4.0f',
            247: '-4.0f'}

PRELUDE = r"""
float  F(uint x) { return asfloat(x); }
uint   U(float x) { return asuint(x); }
uint   I2U(int x) { return asuint(x); }
int    S(uint x) { return asint(x); }
float  MulLegacy(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }
uint   Bfe(uint v, uint off, uint w) { off &= 31; w &= 31; return w == 0 ? 0 : (v >> off) & ((1u << w) - 1u); }
int    BfeI(uint v, uint off, uint w) {
    off &= 31; w &= 31; if (w == 0) return 0;
    return asint(v << (32 - off - w)) >> (32 - w);
}
uint   PackHalf(float a, float b) { return f32tof16(a) | (f32tof16(b) << 16); }
float  Med3(float a, float b, float c) { return max(min(a, b), min(max(a, b), c)); }
int    Med3I(int a, int b, int c) { return max(min(a, b), min(max(a, b), c)); }
uint   Med3U(uint a, uint b, uint c) { return max(min(a, b), min(max(a, b), c)); }
// Typed buffer fetch: GCN data format (dfmt) / number format (nfmt).
uint FmtComp(uint bits, uint n, uint nfmt) {
    uint maxu = n >= 32u ? 0xffffffffu : ((1u << n) - 1u);
    int sv = n >= 32u ? asint(bits) : (asint(bits << (32u - n)) >> (32u - n));
    switch (nfmt) {
    case 0u: return asuint(float(bits) / float(maxu));                                     // unorm
    case 1u: case 6u: return asuint(max(float(sv) / float((1u << (n - 1u)) - 1u), -1.0f)); // snorm
    case 2u: return asuint(float(bits));                                                   // uscaled
    case 3u: return asuint(float(sv));                                                     // sscaled
    case 4u: return bits;                                                                  // uint
    case 5u: return asuint(sv);                                                            // sint
    default: return n == 16u ? asuint(f16tof32(bits)) : bits;                              // float
    }
}
// Component bit widths / offsets per data format (x, y, z, w), 0 = absent.
static const uint4 kFmtWidth[16] = {
    uint4(0, 0, 0, 0), uint4(8, 0, 0, 0), uint4(16, 0, 0, 0), uint4(8, 8, 0, 0), uint4(32, 0, 0, 0),
    uint4(16, 16, 0, 0), uint4(11, 11, 10, 0), uint4(10, 11, 11, 0), uint4(10, 10, 10, 2), uint4(2, 10, 10, 10),
    uint4(8, 8, 8, 8), uint4(32, 32, 0, 0), uint4(16, 16, 16, 16), uint4(32, 32, 32, 0), uint4(32, 32, 32, 32),
    uint4(0, 0, 0, 0) };
uint4 FetchFormat(ByteAddressBuffer b, uint a, uint dfmt, uint nfmt) {
    uint4 wd = kFmtWidth[dfmt & 15u];
    uint4 d = b.Load4(a & ~3u);
    uint4 r = uint4(0u, 0u, 0u, (nfmt == 4u || nfmt == 5u) ? 1u : asuint(1.0f));
    uint off = (a & 3u) * 8u;
    [unroll] for (uint c = 0; c < 4; ++c) {
        uint w = wd[c];
        if (w != 0u) {
            uint idx = off >> 5, sh = off & 31u;
            uint lo = idx == 0u ? d.x : idx == 1u ? d.y : idx == 2u ? d.z : d.w;
            uint hi = idx == 0u ? d.y : idx == 1u ? d.z : idx == 2u ? d.w : 0u;
            uint v = sh == 0u ? lo : ((lo >> sh) | (hi << (32u - sh)));
            if (w < 32u) v &= (1u << w) - 1u;
            uint conv = FmtComp(v, w, nfmt);
            r.x = c == 0u ? conv : r.x; r.y = c == 1u ? conv : r.y;
            r.z = c == 2u ? conv : r.z; r.w = c == 3u ? conv : r.w;
        }
        off += w;
    }
    return r;
}// Destination swizzle from V# word 3 (0 = 0, 1 = 1, 4..7 = x..w).
uint SelComp(uint4 r, uint sel, uint nfmt) {
    uint one = (nfmt == 4u || nfmt == 5u) ? 1u : asuint(1.0f);
    return sel == 4u ? r.x : sel == 5u ? r.y : sel == 6u ? r.z : sel == 7u ? r.w : sel == 1u ? one : 0u;
}
float  CubeId(float x, float y, float z) {
    float ax = abs(x), ay = abs(y), az = abs(z);
    if (az >= ax && az >= ay) return z < 0 ? 5.0f : 4.0f;
    if (ay >= ax) return y < 0 ? 3.0f : 2.0f;
    return x < 0 ? 1.0f : 0.0f;
}
float  CubeSc(float x, float y, float z) {
    float ax = abs(x), ay = abs(y), az = abs(z);
    if (az >= ax && az >= ay) return z < 0 ? -x : x;
    if (ay >= ax) return x;
    return x < 0 ? z : -z;
}
float  CubeTc(float x, float y, float z) {
    float ax = abs(x), ay = abs(y), az = abs(z);
    if (az >= ax && az >= ay) return -y;
    if (ay >= ax) return y < 0 ? -z : z;
    return -y;
}
float  CubeMa(float x, float y, float z) {
    float ax = abs(x), ay = abs(y), az = abs(z);
    if (az >= ax && az >= ay) return 2.0f * z;
    if (ay >= ax) return 2.0f * y;
    return 2.0f * x;
}
"""


class Unsupported(Exception):
    pass


_GUARD = re.compile(r'(v\d+) = exec \? (.+?) : \1;')


def _location(key: str):
    """Usage-table location of a descriptor key: 'userN' -> N (user SGPR);
    'userP+0xOFF+0' (loaded through the extended-table pointer at sP) ->
    16 + OFF/4. Deeper chains have no single location (None)."""
    m = re.fullmatch(r'user(\d+)', key)
    if m:
        return int(m.group(1))
    m = re.fullmatch(r'user(\d+)\+0x([0-9a-f]+)\+0', key)
    if m:
        return 16 + int(m.group(2), 16) // 4
    m = re.fullmatch(r'vertex(\d+):sem(\d+)', key)
    if m:
        return 1000 + int(m.group(1))  # vertex buffer k
    return None


def _rw_fetch() -> str:
    """FetchFormat for read/write buffers (HLSL has no common base type)."""
    start = PRELUDE.index('uint4 FetchFormat(')
    end = PRELUDE.index('// Destination swizzle')
    return PRELUDE[start:end].replace('ByteAddressBuffer b', 'RWByteAddressBuffer b')


def _writes_exec(i) -> bool:
    f = i.fields
    if 'saveexec' in i.name or '_cmpx_' in i.name or '_cmpsx_' in i.name:
        return True
    if i.encoding in ('SOP1', 'SOP2', 'SOPK') and f.get('sdst') in (126, 127):
        return True
    return i.encoding == 'VOP3' and i.name.startswith('v_cmp') and f.get('vdst') in (126, 127)


@dataclass
class Binding:
    kind: str      # 'texture', 'sampler', 'raw' (ByteAddressBuffer)
    key: str       # provenance, e.g. "user2" or "user2+0x40" or "user2+0x40/load+0x10"
    name: str
    slot: int
    array: bool = False


@dataclass
class PsInfo:
    """Per-shader state from the shader object (registers after the code pointer)."""
    input_addr: int = 0x2   # PS: SPI_PS_INPUT_ADDR (default: perspective centre i/j)
    user_sgprs: int = 16
    stage: str = 'pixel'
    semantics: list = field(default_factory=list)  # VS: (semantic, first vgpr, components)
    outputs: int = 0                               # VS: exported parameter count
    # Compute: COMPUTE_PGM_RSRC2 and NUM_THREAD_X/Y/Z.
    rsrc2: int = 0
    threads: tuple = (64, 1, 1)
    # PS: SPI_SHADER_COL_FORMAT, 4 bits per MRT (default FP16 everywhere).
    col_format: int = 0x44444444
    # Descriptor keys of textures the engine binds as 3D (the T# type is only
    # known at run time; MIMG instructions don't encode the address count).
    volumes: frozenset = frozenset()
    # Interface semantics (VS: per output parameter, PS: per input attribute),
    # from the stage headers; the linker pairs PS inputs with VS outputs by
    # semantic, so both use TEXCOORD<semantic - 0x0f> (identity by default).
    io_semantics: tuple = ()


@dataclass
class Translator:
    code: bytes
    info: PsInfo = field(default_factory=PsInfo)
    lines: list = field(default_factory=list)
    bindings: dict = field(default_factory=dict)
    sym: dict = field(default_factory=dict)       # sgpr -> provenance key of its value
    masks: set = field(default_factory=set)       # sgpr pair bases currently holding lane masks
    max_v: int = 0
    attrs: set = field(default_factory=set)
    exports: dict = field(default_factory=dict)   # target -> components
    used_pos: bool = False
    used_face: bool = False
    tex_slots: int = 0
    vcc_scalar: bool = False
    vcc_hi_scalar: bool = False
    uses_lds: bool = False
    uav_slots: int = 0
    rw_keys: set = field(default_factory=set)      # buffers this shader also writes
    stored_keys: set = field(default_factory=set)
    smp_slots: int = 0
    cur_k: int = 0            # index of the instruction being translated
    dirty_from: int = 0       # first instruction index where EXEC may be partial
    used_s: set = field(default_factory=set)

    # ----------------------------------------------------------- operands --
    def io_index(self, k: int) -> int:
        s = self.info.io_semantics[k] if k < len(self.info.io_semantics) else None
        return s - 0x0f if s is not None and s >= 0x0f else k

    def interface(self, prefix: str, used) -> list:
        """VS output / PS input members in TEXCOORD order. D3D11 links the
        stages by register, not by semantic name, so every index up to the
        highest one is declared (gaps as unused fillers) and TEXCOORD<n>
        lands in the same register on both sides."""
        by_index = {self.io_index(k): k for k in used}
        return [f'    float4 {prefix}{by_index[n]} : TEXCOORD{n};' if n in by_index else
                f'    float4 {prefix}_gap{n} : TEXCOORD{n};'
                for n in range(max(by_index) + 1 if by_index else 0)]

    def vreg(self, n: int) -> str:
        self.max_v = max(self.max_v, n)
        return f'v{n}'

    def sreg(self, n: int) -> str:
        if n == 124:
            return 'm0'
        if n == 106:
            return 'vcc_lo'
        if n == 107:
            return 'vcc_hi'
        if n == 126:
            return 'exec_lo'
        if n == 127:
            return 'exec_hi'
        if n < 104:
            return f's{n}'
        raise Unsupported(f'scalar register {n}')

    def src_u(self, code: int, lit) -> str:
        if code >= 256:
            return self.vreg(code - 256)
        if code < 104 or code in (106, 107, 124, 126, 127):
            if code == 106:  # vcc_lo: a scalar temp, or a lane mask (this lane's bit)
                return 'vcc_lo' if self.vcc_scalar else '(vcc ? 1u : 0u)'
            if code == 126:
                return '(exec ? 1u : 0u)'
            if code == 107:  # vcc_hi: a scalar temp once written as one, else lanes 32-63
                return 'vcc_hi' if self.vcc_hi_scalar else '0u'
            if code == 127:
                return '0u'
            return self.sreg(code)
        if code == 128:
            return '0u'
        if 129 <= code <= 192:
            return f'{code - 128}u'
        if 193 <= code <= 208:
            return f'I2U({-(code - 192)})'
        if code in F_INLINE:
            return f'U({F_INLINE[code]})'
        if code == 255:
            return f'0x{lit:08x}u'
        if code == 253:
            return '(scc ? 1u : 0u)'
        if code == 251:
            return '(vcc ? 0u : 1u)'
        if code == 252:
            return '(exec ? 0u : 1u)'
        raise Unsupported(f'operand {code}')

    def src_f(self, code: int, lit, abs_=0, neg=0) -> str:
        e = F_INLINE[code] if code in F_INLINE else f'F({self.src_u(code, lit)})'
        if abs_:
            e = f'abs({e})'
        if neg:
            e = f'(-{e})'
        return e

    def mask(self, code: int) -> str:
        """A 64-bit lane-mask operand as a per-lane bool expression."""
        if code == 106:
            return 'vcc'
        if code == 126:
            return 'exec'
        if code == 128:
            return 'false'
        if code == 193:  # -1: all lanes
            return 'true'
        if code < 104:
            self.masks.add(code)
            return f'k{code}'
        if code == 255:
            return 'true'
        raise Unsupported(f'mask operand {code}')

    def set_mask(self, code: int, expr: str):
        if code == 106:
            self.emit(f'vcc = {expr};')
            self.vcc_scalar = self.vcc_hi_scalar = False
        elif code == 126:
            self.emit(f'exec = {expr};')
        elif code < 104:
            self.masks.add(code)
            self.sym.pop(code, None)
            self.sym.pop(code + 1, None)
            self.emit(f'k{code} = {expr};')
        else:
            raise Unsupported(f'mask dest {code}')

    def emit(self, s: str):
        # Before any instruction can change EXEC every lane is active, so
        # masked writes are plain writes (keeps fxc fast on big shaders).
        if self.cur_k < self.dirty_from:
            s = _GUARD.sub(r'\1 = \2;', s)
        self.lines.append(s)

    def vset(self, n: int, expr: str):
        self.emit(f'{self.vreg(n)} = exec ? ({expr}) : v{n};')

    def sset(self, n: int, expr: str, provenance=None):
        if n == 124:
            self.emit(f'm0 = {expr};')
            return
        if n == 107:  # the compiler also uses vcc_hi as a plain scalar (the lighting CS's tile y)
            self.emit(f'vcc_hi = {expr};')
            self.vcc_hi_scalar = True
            return
        if n == 127:
            return  # exec_hi: lanes 32-63
        if n == 106:
            self.emit(f'vcc_lo = {expr}; vcc = vcc_lo != 0u;')
            self.vcc_scalar = True
            return
        if n == 126:
            self.emit(f'exec = ({expr}) != 0u;')
            return
        self.emit(f'{self.sreg(n)} = {expr};')
        if provenance is None:
            self.sym.pop(n, None)
        else:
            self.sym[n] = provenance

    # ---------------------------------------------------------- resources --
    def binding(self, kind: str, key: str, array=False) -> Binding:
        if kind == 'raw' and key in self.rw_keys:
            kind = 'rwraw'  # read and written: one UAV for both
        bkey = (kind, key, array)
        if bkey not in self.bindings:
            if kind in ('uav', 'rwraw'):
                slot = self.uav_slots
                self.uav_slots += 1
                name = f'{"uav" if kind == "uav" else "rw"}{slot}'
                self.bindings[bkey] = Binding(kind, key, name, slot, array)
                return self.bindings[bkey]
            if kind in ('sampler', 'sampler_cmp'):
                slot = self.smp_slots
                self.smp_slots += 1
                name = f'smp{slot}'
            else:
                slot = self.tex_slots
                self.tex_slots += 1
                name = f'{"tex" if kind == "texture" else "raw"}{slot}'
            self.bindings[bkey] = Binding(kind, key, name, slot, array)
        return self.bindings[bkey]

    def desc_key(self, base: int, count: int) -> str:
        """Provenance of a descriptor occupying s[base .. base+count-1]."""
        keys = [self.sym.get(base + i) for i in range(count)]
        if keys[0] is None:
            raise Unsupported(f'descriptor s{base} has unknown origin')
        root = keys[0]
        return root

    def table_key(self, base: int) -> str:
        k = self.sym.get(base)
        if k is None:
            raise Unsupported(f'pointer s[{base}:{base + 1}] has unknown origin')
        return k

    # -------------------------------------------------------- translation --
    def translate(self) -> str:
        ins = g.decode(self.code)
        for n in range(self.info.user_sgprs):
            self.sym[n] = f'user{n}'
        body = self.structure(ins)
        if self.stored_keys - self.rw_keys:
            # Second pass: buffers that are written are bound read/write everywhere.
            again = Translator(self.code, self.info, rw_keys=self.stored_keys | self.rw_keys)
            return again.translate()
        return self.assemble(body)

    def structure(self, ins) -> list:
        """Splits into blocks; emits per-block reach flags and loops."""
        by_off = {i.offset: k for k, i in enumerate(ins)}
        leaders = {0}
        branches = {}
        # Back edges (instruction index -> target index), needed to keep the
        # forward EXECZ branches that leave a loop: in the per-lane model a
        # lane whose EXEC is empty must leave the loop, otherwise the
        # unconditional back edge spins forever.
        back = []
        for k, i in enumerate(ins):
            if i.encoding == 'SOPP' and i.name.startswith(('s_branch', 's_cbranch')) and 'simm16' in i.fields:
                simm = i.fields['simm16']
                simm = simm - 0x10000 if simm & 0x8000 else simm
                t = by_off.get(i.offset + 4 + simm * 4)
                if t is not None and t <= k:
                    back.append((t, k))
        for k, i in enumerate(ins):
            if i.encoding == 'SOPP' and i.name in ('s_branch', 's_cbranch_scc0', 's_cbranch_scc1',
                                                   's_cbranch_vccz', 's_cbranch_vccnz', 's_cbranch_execz',
                                                   's_cbranch_execnz'):
                simm = i.fields['simm16']
                simm = simm - 0x10000 if simm & 0x8000 else simm
                target = i.offset + 4 + simm * 4
                if target not in by_off:
                    raise Unsupported('branch into the middle of an instruction')
                tk = by_off[target]
                # Forward EXEC-only branches only skip masked work, unless
                # they exit an enclosing loop (target past its back edge).
                if i.name in ('s_cbranch_execz',) and tk > k:
                    if not any(t <= k < s < tk for t, s in back):
                        continue
                branches[k] = (i.name, tk)
                leaders.add(tk)
                if k + 1 < len(ins):
                    leaders.add(k + 1)
            elif i.name == 's_swappc_b64' and self.info.stage == 'vertex' and k <= 2:
                pass  # fetch-shader call: synthesised in op_sop1
            elif i.name in ('s_setpc_b64', 's_swappc_b64', 's_cbranch_g_fork', 's_cbranch_join'):
                raise Unsupported(i.name)
        order = sorted(leaders)
        blocks = []
        for b, start in enumerate(order):
            end = order[b + 1] if b + 1 < len(order) else len(ins)
            blocks.append((start, end))
        block_of = {start: b for b, (start, _) in enumerate(blocks)}
        # Loops: back edges target <= source.
        loops = []
        for k, (name, tk) in branches.items():
            src_b = max(b for b, (s, e) in enumerate(blocks) if s <= k < e)
            tgt_b = block_of[tk]
            if tgt_b <= src_b:
                loops.append((tgt_b, src_b, k))
        for a in loops:
            for b in loops:
                if a is not b and a[0] < b[0] <= a[1] < b[1]:
                    raise Unsupported('overlapping loops')
        self.blocks, self.block_of, self.branches, self.loops = blocks, block_of, branches, loops
        self.ins = ins
        # First instruction that can make EXEC partial; inside a loop, the
        # whole loop is affected (later iterations run with the new EXEC).
        first = next((k for k, x in enumerate(ins) if _writes_exec(x)), len(ins))
        for head, tail, _ in loops:
            hs, te = blocks[head][0], blocks[tail][1]
            if hs <= first < te:
                first = min(first, hs)
        self.dirty_from = first
        out = []
        self.lines = out
        self.emit('bool L0 = true;')
        for b in range(1, len(blocks)):
            self.emit(f'bool L{b} = false;')
        self.emit_range(0, len(blocks) - 1)
        return out

    def emit_range(self, first: int, last: int):
        b = first
        while b <= last:
            loop = next((l for l in self.loops if l[0] == b and l[1] <= last and (l[0], l[1]) != getattr(
                self, '_open', None)), None)
            if loop is not None:
                head, tail, _ = loop
                outer = getattr(self, '_open', None)
                self._open = (head, tail)
                self.emit(f'[loop] for (uint it{head} = 0; it{head} < 65536u; ++it{head}) {{')
                self.emit(f'bool B{head} = false;')
                self.emit_range(head, tail)
                self.emit(f'if (!B{head}) break;')
                self.emit(f'L{head} = true;')
                for inner in range(head + 1, tail + 1):
                    self.emit(f'L{inner} = false;')
                self.emit('}')
                self._open = outer
                b = tail + 1
                continue
            self.emit_block(b)
            b += 1

    def emit_block(self, b: int):
        start, end = self.blocks[b]
        self.emit(f'if (L{b}) {{')
        last = self.ins[end - 1]
        falls_through = True
        for k in range(start, end):
            i = self.ins[k]
            self.cur_k = k
            if k in self.branches:
                name, tk = self.branches[k]
                cond = {'s_branch': 'true', 's_cbranch_scc0': '!scc', 's_cbranch_scc1': 'scc',
                        's_cbranch_vccz': '!vcc', 's_cbranch_vccnz': 'vcc', 's_cbranch_execz': '!exec',
                        's_cbranch_execnz': 'exec'}[name]
                tb = self.block_of[tk]
                if tb <= b:  # back edge
                    self.emit(f'if ({cond}) B{tb} = true;')
                else:
                    self.emit(f'if ({cond}) L{tb} = true;')
                if name == 's_branch':
                    falls_through = False
                else:
                    if b + 1 < len(self.blocks):
                        self.emit(f'if (!({cond})) L{b + 1} = true;')
                    falls_through = False
                continue
            self.instr(i)
            if i.name == 's_endpgm':
                falls_through = False
        if falls_through and b + 1 < len(self.blocks) and last.name != 's_endpgm':
            self.emit(f'L{b + 1} = true;')
        self.emit('}')

    # ---------------------------------------------------------------- ops --
    def instr(self, i):
        e, n, f, lit = i.encoding, i.name, i.fields, i.literal
        handler = getattr(self, 'op_' + e.lower())
        handler(i, n, f, lit)

    def op_sopp(self, i, n, f, lit):
        if n == 's_endpgm':
            self.emit('return;' if self.info.stage == 'compute' else 'return o;')
        elif n.startswith('s_cbranch') or n == 's_branch':
            pass  # EXEC-only skip branch (structured branches are handled by the block emitter)
        elif n == 's_barrier' and self.info.stage == 'compute':
            self.emit('GroupMemoryBarrierWithGroupSync();')
        elif n in ('s_nop', 's_waitcnt', 's_sendmsg', 's_barrier', 's_setprio', 's_sleep', 's_icache_inv',
                   's_ttracedata', 's_incperflevel', 's_decperflevel', 's_trap', 's_sethalt', 's_setkill'):
            pass
        else:
            raise Unsupported(n)

    def op_smrd(self, i, n, f, lit):
        if n in ('s_dcache_inv', 's_dcache_inv_vol'):
            return
        if n == 's_memtime':
            self.sset(f['sdst'], '0u')
            self.sset(f['sdst'] + 1, '0u')
            return
        count = {'dword': 1, 'dwordx2': 2, 'dwordx4': 4, 'dwordx8': 8, 'dwordx16': 16}[n.split('_')[-1]]
        if f['imm']:
            off_expr, off_key = str(f['offset'] * 4), f'0x{f["offset"] * 4:x}'
        elif lit is not None:
            off_expr, off_key = str(lit), f'0x{lit:x}'
        else:
            off_expr, off_key = f'{self.sreg(f["offset"])}', None
        if n.startswith('s_buffer_load'):
            key = self.desc_key(f['sbase'], 4)
        else:
            key = self.table_key(f['sbase'])
        raw = self.binding('raw', key)
        # A register offset may be one of the destinations (s_buffer_load_dwordx8
        # s[0:7], ..., s0): read it once before the first write.
        hold = off_key is None and f['sdst'] <= f['offset'] < f['sdst'] + count and count > 1
        if hold:
            self.emit(f'{{ uint soff = {off_expr};')
            off_expr = 'soff'
        for k in range(count):
            prov = f'{key}+{off_key}+{4 * k:x}' if off_key is not None else None
            self.sset(f['sdst'] + k, f'{raw.name}.Load(({off_expr}) + {4 * k}u)', prov)
        if hold:
            self.emit('}')

    def op_sop1(self, i, n, f, lit):
        d, s0 = f['sdst'], f['ssrc0']
        if n == 's_mov_b32':
            prov = self.sym.get(s0) if s0 < 104 else None
            self.sset(d, self.src_u(s0, lit), prov)
        elif n == 's_mov_b64':
            if s0 in (106, 126) or s0 in self.masks or d in (106, 126):
                self.set_mask(d, self.mask(s0))
            else:
                p0 = self.sym.get(s0) if s0 < 104 else None
                p1 = self.sym.get(s0 + 1) if s0 < 104 else None
                hi = self.src_u(s0 + 1, lit) if s0 < 104 else ('I2U(-1)' if s0 == 193 else '0u')
                self.sset(d, self.src_u(s0, lit), p0)
                self.sset(d + 1, hi, p1)
        elif n == 's_not_b32':
            self.sset(d, f'~{self.src_u(s0, lit)}')
            self.emit(f'scc = {self.sreg(d)} != 0;')
        elif n == 's_not_b64':
            self.set_mask(d, f'!{self.mask(s0)}')
            self.emit(f'scc = {self.mask(d)};')
        elif n in ('s_wqm_b64', 's_wqm_b32'):
            self.set_mask(d, self.mask(s0))
        elif n.endswith('_saveexec_b64'):
            src = self.mask(s0)
            op = n[2:].split('_')[0]
            new = {'and': f'{src} && exec', 'or': f'{src} || exec', 'xor': f'{src} != exec',
                   'andn2': f'{src} && !exec', 'orn2': f'{src} || !exec', 'nand': f'!({src} && exec)',
                   'nor': f'!({src} || exec)', 'xnor': f'{src} == exec'}[op]
            # Read the source before d (which may be the source) takes the old exec.
            self.emit(f'{{ bool sx = {new};')
            self.set_mask(d, 'exec')
            self.emit('exec = sx; }')
            self.emit('scc = exec;')
        elif n == 's_swappc_b64':
            self.emit_fetch()
        elif n == 's_brev_b32':
            self.sset(d, f'reversebits({self.src_u(s0, lit)})')
        elif n == 's_bcnt1_i32_b32':
            self.sset(d, f'countbits({self.src_u(s0, lit)})')
            self.emit(f'scc = {self.sreg(d)} != 0;')
        elif n == 's_bcnt1_i32_b64':
            self.sset(d, f'({self.mask(s0)} ? 1u : 0u)')
        elif n == 's_ff1_i32_b32':
            self.sset(d, f'firstbitlow({self.src_u(s0, lit)})')
        elif n == 's_flbit_i32_b32':
            self.sset(d, f'(31u - firstbithigh({self.src_u(s0, lit)}))')
        elif n == 's_sext_i32_i8':
            self.sset(d, f'I2U((S({self.src_u(s0, lit)}) << 24) >> 24)')
        elif n == 's_sext_i32_i16':
            self.sset(d, f'I2U((S({self.src_u(s0, lit)}) << 16) >> 16)')
        elif n == 's_abs_i32':
            self.sset(d, f'I2U(abs(S({self.src_u(s0, lit)})))')
        elif n == 's_bitset0_b32':
            self.sset(d, f'{self.sreg(d)} & ~(1u << ({self.src_u(s0, lit)} & 31u))')
        elif n == 's_bitset1_b32':
            self.sset(d, f'{self.sreg(d)} | (1u << ({self.src_u(s0, lit)} & 31u))')
        elif n == 's_cmov_b32':
            self.sset(d, f'scc ? {self.src_u(s0, lit)} : {self.sreg(d)}')
        elif n == 's_cmov_b64':
            self.set_mask(d, f'scc ? {self.mask(s0)} : {self.mask(d)}')
        else:
            raise Unsupported(n)

    def op_sop2(self, i, n, f, lit):
        d, a, b = f['sdst'], f['ssrc0'], f['ssrc1']
        if n.endswith('_b64') and n.split('_')[1] in ('and', 'or', 'xor', 'andn2', 'orn2', 'nand', 'nor', 'xnor'):
            x, y = self.mask(a), self.mask(b)
            expr = {'and': f'{x} && {y}', 'or': f'{x} || {y}', 'xor': f'{x} != {y}', 'andn2': f'{x} && !{y}',
                    'orn2': f'{x} || !{y}', 'nand': f'!({x} && {y})', 'nor': f'!({x} || {y})',
                    'xnor': f'{x} == {y}'}[n.split('_')[1]]
            self.set_mask(d, f'({expr})')
            self.emit(f'scc = {self.mask(d)};')
            return
        if n == 's_cselect_b64':
            self.set_mask(d, f'(scc ? {self.mask(a)} : {self.mask(b)})')
            return
        x, y = self.src_u(a, lit), self.src_u(b, lit)
        u32 = {
            's_add_u32': (f'{x} + {y}', f'({x} + {y}) < {x}'),
            's_sub_u32': (f'{x} - {y}', f'{y} > {x}'),
            's_add_i32': (f'{x} + {y}', None),
            's_sub_i32': (f'{x} - {y}', None),
            's_addc_u32': (f'{x} + {y} + (scc ? 1u : 0u)', None),
            's_subb_u32': (f'{x} - {y} - (scc ? 1u : 0u)', None),
            's_min_i32': (f'I2U(min(S({x}), S({y})))', f'S({x}) < S({y})'),
            's_min_u32': (f'min({x}, {y})', f'{x} < {y}'),
            's_max_i32': (f'I2U(max(S({x}), S({y})))', f'S({x}) > S({y})'),
            's_max_u32': (f'max({x}, {y})', f'{x} > {y}'),
            's_cselect_b32': (f'(scc ? {x} : {y})', 'keep'),
            's_and_b32': (f'{x} & {y}', 'nz'),
            's_or_b32': (f'{x} | {y}', 'nz'),
            's_xor_b32': (f'{x} ^ {y}', 'nz'),
            's_andn2_b32': (f'{x} & ~{y}', 'nz'),
            's_orn2_b32': (f'{x} | ~{y}', 'nz'),
            's_nand_b32': (f'~({x} & {y})', 'nz'),
            's_nor_b32': (f'~({x} | {y})', 'nz'),
            's_xnor_b32': (f'~({x} ^ {y})', 'nz'),
            's_lshl_b32': (f'{x} << ({y} & 31u)', 'nz'),
            's_lshr_b32': (f'{x} >> ({y} & 31u)', 'nz'),
            's_ashr_i32': (f'I2U(S({x}) >> ({y} & 31u))', 'nz'),
            's_bfm_b32': (f'((1u << ({x} & 31u)) - 1u) << ({y} & 31u)', 'keep'),
            's_mul_i32': (f'I2U(S({x}) * S({y}))', 'keep'),
            's_bfe_u32': (f'Bfe({x}, {y} & 31u, ({y} >> 16) & 127u)', 'nz'),
            's_bfe_i32': (f'I2U(BfeI({x}, {y} & 31u, ({y} >> 16) & 127u))', 'nz'),
            's_absdiff_i32': (f'I2U(abs(S({x}) - S({y})))', 'nz'),
        }
        if n not in u32:
            raise Unsupported(n)
        expr, scc = u32[n]
        if scc not in (None, 'keep', 'nz'):
            self.emit(f'scc = {scc};')
        self.sset(d, expr)
        if scc == 'nz':
            self.emit(f'scc = {self.sreg(d)} != 0u;')

    def op_sopc(self, i, n, f, lit):
        x, y = self.src_u(f['ssrc0'], lit), self.src_u(f['ssrc1'], lit)
        op, ty = n.split('_')[2], n.split('_')[3]
        if n.startswith('s_bitcmp'):
            bit = f'(({x} >> ({y} & 31u)) & 1u)'
            self.emit(f'scc = {bit} == {"0u" if "bitcmp0" in n else "1u"};')
            return
        if ty == 'i32':
            x, y = f'S({x})', f'S({y})'
        rel = {'eq': '==', 'lg': '!=', 'gt': '>', 'ge': '>=', 'lt': '<', 'le': '<='}[op]
        self.emit(f'scc = {x} {rel} {y};')

    def op_sopk(self, i, n, f, lit):
        d, k = f['sdst'], f['simm16']
        ks = k - 0x10000 if k & 0x8000 else k
        if n == 's_movk_i32':
            self.sset(d, f'I2U({ks})')
        elif n == 's_addk_i32':
            self.sset(d, f'{self.sreg(d)} + I2U({ks})')
        elif n == 's_mulk_i32':
            self.sset(d, f'I2U(S({self.sreg(d)}) * {ks})')
        elif n == 's_cmovk_i32':
            self.sset(d, f'scc ? I2U({ks}) : {self.sreg(d)}')
        elif n.startswith('s_cmpk_'):
            op, ty = n.split('_')[2], n.split('_')[3]
            rel = {'eq': '==', 'lg': '!=', 'gt': '>', 'ge': '>=', 'lt': '<', 'le': '<='}[op]
            lhs = f'S({self.sreg(d)})' if ty == 'i32' else self.sreg(d)
            rhs = str(ks) if ty == 'i32' else f'{k}u'
            self.emit(f'scc = {lhs} {rel} {rhs};')
        elif n == 's_getreg_b32':
            self.sset(d, '0u')
        elif n in ('s_setreg_b32', 's_setreg_imm32_b32'):
            pass
        else:
            raise Unsupported(n)

    # Vector ALU: one expression builder shared by VOP1/VOP2/VOP3.
    def valu(self, n, srcs_u, srcs_f, dst, extra):
        """srcs_u/srcs_f: callables index -> uint / float expression.
        Returns ('v', expr_uint) or handles masks itself (returns None)."""
        a_f, b_f, c_f = (lambda k=k: srcs_f(k) for k in range(3))
        a_u, b_u, c_u = (lambda k=k: srcs_u(k) for k in range(3))
        F1 = {
            'v_mov_b32': lambda: a_u(), 'v_readfirstlane_b32': lambda: a_u(), 'v_mov_fed_b32': lambda: a_u(),
            'v_not_b32': lambda: f'~{a_u()}', 'v_bfrev_b32': lambda: f'reversebits({a_u()})',
            'v_ffbh_u32': lambda: f'(31u - firstbithigh({a_u()}))', 'v_ffbl_b32': lambda: f'firstbitlow({a_u()})',
            'v_ffbh_i32': lambda: f'(31u - firstbithigh(S({a_u()})))',
            'v_cvt_f32_i32': lambda: f'U(float(S({a_u()})))', 'v_cvt_f32_u32': lambda: f'U(float({a_u()}))',
            'v_cvt_u32_f32': lambda: f'uint(max({a_f()}, 0.0f))', 'v_cvt_i32_f32': lambda: f'I2U(int({a_f()}))',
            'v_cvt_rpi_i32_f32': lambda: f'I2U(int(floor({a_f()} + 0.5f)))',
            'v_cvt_flr_i32_f32': lambda: f'I2U(int(floor({a_f()})))',
            'v_cvt_f16_f32': lambda: f'f32tof16({a_f()})', 'v_cvt_f32_f16': lambda: f'U(f16tof32({a_u()}))',
            'v_cvt_f32_ubyte0': lambda: f'U(float({a_u()} & 255u))',
            'v_cvt_f32_ubyte1': lambda: f'U(float(({a_u()} >> 8) & 255u))',
            'v_cvt_f32_ubyte2': lambda: f'U(float(({a_u()} >> 16) & 255u))',
            'v_cvt_f32_ubyte3': lambda: f'U(float({a_u()} >> 24))',
            'v_cvt_off_f32_i4': lambda: f'U(float(BfeI({a_u()}, 0u, 4u)) / 16.0f)',
            'v_fract_f32': lambda: f'U(frac({a_f()}))', 'v_trunc_f32': lambda: f'U(trunc({a_f()}))',
            'v_ceil_f32': lambda: f'U(ceil({a_f()}))', 'v_rndne_f32': lambda: f'U(round({a_f()}))',
            'v_floor_f32': lambda: f'U(floor({a_f()}))', 'v_exp_f32': lambda: f'U(exp2({a_f()}))',
            'v_exp_legacy_f32': lambda: f'U(exp2({a_f()}))',
            'v_log_f32': lambda: f'U(log2({a_f()}))', 'v_log_clamp_f32': lambda: f'U(max(log2({a_f()}), -3.4e38f))',
            'v_log_legacy_f32': lambda: f'U(log2({a_f()}))',
            'v_rcp_f32': lambda: f'U(rcp({a_f()}))', 'v_rcp_iflag_f32': lambda: f'U(rcp({a_f()}))',
            'v_rcp_clamp_f32': lambda: f'U(clamp(rcp({a_f()}), -3.4e38f, 3.4e38f))',
            'v_rcp_legacy_f32': lambda: f'U({a_f()} == 0.0f ? 0.0f : rcp({a_f()}))',
            'v_rsq_f32': lambda: f'U(rsqrt({a_f()}))', 'v_rsq_clamp_f32': lambda: f'U(min(rsqrt({a_f()}), 3.4e38f))',
            'v_rsq_legacy_f32': lambda: f'U(rsqrt({a_f()}))',
            'v_sqrt_f32': lambda: f'U(sqrt({a_f()}))',
            'v_sin_f32': lambda: f'U(sin({a_f()} * 6.28318530718f))',
            'v_cos_f32': lambda: f'U(cos({a_f()} * 6.28318530718f))',
            'v_frexp_mant_f32': lambda: f'U(frexp({a_f()}, tmp_e))',
            'v_frexp_exp_i32_f32': lambda: f'I2U(int(frexp({a_f()}, tmp_e) * 0.0f + tmp_e))',
        }
        if n in F1:
            return F1[n]()
        F2 = {
            'v_add_f32': lambda: f'U({a_f()} + {b_f()})', 'v_sub_f32': lambda: f'U({a_f()} - {b_f()})',
            'v_subrev_f32': lambda: f'U({b_f()} - {a_f()})', 'v_mul_f32': lambda: f'U({a_f()} * {b_f()})',
            'v_mul_legacy_f32': lambda: f'U(MulLegacy({a_f()}, {b_f()}))',
            'v_min_f32': lambda: f'U(min({a_f()}, {b_f()}))', 'v_max_f32': lambda: f'U(max({a_f()}, {b_f()}))',
            'v_min_legacy_f32': lambda: f'U(min({a_f()}, {b_f()}))',
            'v_max_legacy_f32': lambda: f'U(max({a_f()}, {b_f()}))',
            'v_min_i32': lambda: f'I2U(min(S({a_u()}), S({b_u()})))',
            'v_max_i32': lambda: f'I2U(max(S({a_u()}), S({b_u()})))',
            'v_min_u32': lambda: f'min({a_u()}, {b_u()})', 'v_max_u32': lambda: f'max({a_u()}, {b_u()})',
            'v_lshr_b32': lambda: f'({a_u()} >> ({b_u()} & 31u))', 'v_lshrrev_b32': lambda: f'({b_u()} >> ({a_u()} & 31u))',
            'v_ashr_i32': lambda: f'I2U(S({a_u()}) >> ({b_u()} & 31u))',
            'v_ashrrev_i32': lambda: f'I2U(S({b_u()}) >> ({a_u()} & 31u))',
            'v_lshl_b32': lambda: f'({a_u()} << ({b_u()} & 31u))', 'v_lshlrev_b32': lambda: f'({b_u()} << ({a_u()} & 31u))',
            'v_and_b32': lambda: f'({a_u()} & {b_u()})', 'v_or_b32': lambda: f'({a_u()} | {b_u()})',
            'v_xor_b32': lambda: f'({a_u()} ^ {b_u()})',
            'v_bfm_b32': lambda: f'(((1u << ({a_u()} & 31u)) - 1u) << ({b_u()} & 31u))',
            'v_mul_i32_i24': lambda: f'I2U(BfeI({a_u()}, 0u, 24u) * BfeI({b_u()}, 0u, 24u))',
            'v_mul_u32_u24': lambda: f'(({a_u()} & 0xffffffu) * ({b_u()} & 0xffffffu))',
            'v_mul_hi_u32_u24': lambda: '0u',
            'v_mul_hi_i32_i24': lambda: '0u',
            'v_mac_f32': lambda: f'U({a_f()} * {b_f()} + F({dst}))',
            'v_mac_legacy_f32': lambda: f'U(MulLegacy({a_f()}, {b_f()}) + F({dst}))',
            'v_madmk_f32': lambda: f'U({a_f()} * F({extra}) + {b_f()})',
            'v_madak_f32': lambda: f'U({a_f()} * {b_f()} + F({extra}))',
            'v_bcnt_u32_b32': lambda: f'(countbits({a_u()}) + {b_u()})',
            'v_mbcnt_lo_u32_b32': lambda: f'{b_u()}', 'v_mbcnt_hi_u32_b32': lambda: f'{b_u()}',
            'v_ldexp_f32': lambda: f'U(ldexp({a_f()}, float(S({b_u()}))))',
            'v_cvt_pkrtz_f16_f32': lambda: f'PackHalf({a_f()}, {b_f()})',
            'v_cvt_pknorm_u16_f32': lambda: f'(uint(saturate({a_f()}) * 65535.0f + 0.5f) | (uint(saturate({b_f()}) * 65535.0f + 0.5f) << 16))',
            'v_cvt_pknorm_i16_f32': lambda: f'((uint(int(clamp({a_f()}, -1.0f, 1.0f) * 32767.0f)) & 0xffffu) | (uint(int(clamp({b_f()}, -1.0f, 1.0f) * 32767.0f)) << 16))',
            'v_cvt_pk_u16_u32': lambda: f'(({a_u()} & 0xffffu) | ({b_u()} << 16))',
            'v_cvt_pk_i16_i32': lambda: f'(({a_u()} & 0xffffu) | ({b_u()} << 16))',
            'v_readlane_b32': lambda: f'{a_u()}', 'v_writelane_b32': lambda: f'{a_u()}',
        }
        if n in F2:
            return F2[n]()
        F3 = {
            'v_mad_f32': lambda: f'U({a_f()} * {b_f()} + {c_f()})',
            'v_mad_legacy_f32': lambda: f'U(MulLegacy({a_f()}, {b_f()}) + {c_f()})',
            'v_fma_f32': lambda: f'U(mad({a_f()}, {b_f()}, {c_f()}))',
            'v_mad_i32_i24': lambda: f'I2U(BfeI({a_u()}, 0u, 24u) * BfeI({b_u()}, 0u, 24u) + S({c_u()}))',
            'v_mad_u32_u24': lambda: f'(({a_u()} & 0xffffffu) * ({b_u()} & 0xffffffu) + {c_u()})',
            'v_bfe_u32': lambda: f'Bfe({a_u()}, {b_u()}, {c_u()})',
            'v_bfe_i32': lambda: f'I2U(BfeI({a_u()}, {b_u()}, {c_u()}))',
            'v_bfi_b32': lambda: f'(({a_u()} & {b_u()}) | (~{a_u()} & {c_u()}))',
            'v_alignbit_b32': lambda: f'((({c_u()} & 31u) == 0u) ? {b_u()} : (({b_u()} >> ({c_u()} & 31u)) | ({a_u()} << (32u - ({c_u()} & 31u)))))',
            'v_min3_f32': lambda: f'U(min(min({a_f()}, {b_f()}), {c_f()}))',
            'v_max3_f32': lambda: f'U(max(max({a_f()}, {b_f()}), {c_f()}))',
            'v_med3_f32': lambda: f'U(Med3({a_f()}, {b_f()}, {c_f()}))',
            'v_min3_i32': lambda: f'I2U(min(min(S({a_u()}), S({b_u()})), S({c_u()})))',
            'v_max3_i32': lambda: f'I2U(max(max(S({a_u()}), S({b_u()})), S({c_u()})))',
            'v_med3_i32': lambda: f'I2U(Med3I(S({a_u()}), S({b_u()}), S({c_u()})))',
            'v_min3_u32': lambda: f'min(min({a_u()}, {b_u()}), {c_u()})',
            'v_max3_u32': lambda: f'max(max({a_u()}, {b_u()}), {c_u()})',
            'v_med3_u32': lambda: f'Med3U({a_u()}, {b_u()}, {c_u()})',
            'v_sad_u32': lambda: f'(uint(abs(int({a_u()}) - int({b_u()}))) + {c_u()})',
            'v_cubeid_f32': lambda: f'U(CubeId({a_f()}, {b_f()}, {c_f()}))',
            'v_cubesc_f32': lambda: f'U(CubeSc({a_f()}, {b_f()}, {c_f()}))',
            'v_cubetc_f32': lambda: f'U(CubeTc({a_f()}, {b_f()}, {c_f()}))',
            'v_cubema_f32': lambda: f'U(CubeMa({a_f()}, {b_f()}, {c_f()}))',
            'v_mul_lo_u32': lambda: f'({a_u()} * {b_u()})', 'v_mul_lo_i32': lambda: f'({a_u()} * {b_u()})',
            'v_mul_hi_u32': lambda: f'MulHiU({a_u()}, {b_u()})',
            'v_mul_hi_i32': lambda: f'MulHiU({a_u()}, {b_u()})',
            'v_div_fixup_f32': lambda: f'U({c_f()} / {b_f()})',
            'v_div_fmas_f32': lambda: f'U(mad({a_f()}, {b_f()}, {c_f()}))',
            'v_cvt_pk_u8_f32': lambda: f'(({c_u()} & ~(255u << (({b_u()} & 3u) * 8u))) | ((uint(round({a_f()})) & 255u) << (({b_u()} & 3u) * 8u)))',
            'v_lerp_u8': lambda: f'{a_u()}',
        }
        if n in F3:
            return F3[n]()
        raise Unsupported(n)

    def cmp_expr(self, n, a_u, b_u, a_f, b_f):
        parts = n.split('_')  # v_cmp[x|s|sx]_cond_type
        cond, ty = parts[2], parts[3]
        if cond == 'class':
            return f'(ClassMask({a_f}, {b_u}))'
        if ty == 'f32':
            x, y = a_f, b_f
            rel = {'f': 'false', 'lt': f'{x} < {y}', 'eq': f'{x} == {y}', 'le': f'{x} <= {y}', 'gt': f'{x} > {y}',
                   'lg': f'({x} < {y} || {x} > {y})', 'ge': f'{x} >= {y}', 'o': f'({x} == {x} && {y} == {y})',
                   'u': f'({x} != {x} || {y} != {y})', 'nge': f'!({x} >= {y})', 'nlg': f'!({x} < {y} || {x} > {y})',
                   'ngt': f'!({x} > {y})', 'nle': f'!({x} <= {y})', 'neq': f'!({x} == {y})', 'nlt': f'!({x} < {y})',
                   'tru': 'true'}[cond]
            return f'({rel})'
        if ty in ('i32', 'u32'):
            x, y = (f'S({a_u})', f'S({b_u})') if ty == 'i32' else (a_u, b_u)
            rel = {'f': 'false', 'lt': '<', 'eq': '==', 'le': '<=', 'gt': '>', 'ne': '!=', 'ge': '>=', 't': 'true'}[cond]
            return rel if rel in ('false', 'true') else f'({x} {rel} {y})'
        raise Unsupported(n)

    def write_cmp(self, n, expr, sdst=106):
        res = f'(exec && {expr})'
        if '_cmpx_' in n or '_cmpsx_' in n:  # writes EXEC and the compare destination
            self.emit(f'exec = {res};')
            if sdst != 126:
                self.set_mask(sdst, 'exec')
        else:
            self.set_mask(sdst, res)

    # 64-bit float ops: operands are register pairs (lo, hi). Inline float
    # constants are the same values as doubles; a literal is the high dword.
    def src_d(self, code: int, lit, abs_=0, neg=0) -> str:
        if code >= 256:
            e = f'asdouble({self.vreg(code - 256)}, {self.vreg(code - 255)})'
        elif code < 104:
            e = f'asdouble({self.sreg(code)}, {self.sreg(code + 1)})'
        elif code == 255:
            e = f'asdouble(0u, 0x{lit:08x}u)'
        elif code == 128:
            e = '0.0'
        elif 129 <= code <= 192:
            e = f'{code - 128}.0'
        elif 193 <= code <= 208:
            e = f'-{code - 192}.0'
        elif code in F_INLINE:
            e = f'((double){F_INLINE[code]})'
        else:
            raise Unsupported(f'f64 operand {code}')
        if abs_:
            e = f'abs({e})'
        if neg:
            e = f'(-{e})'
        return e

    def f64_op(self, n, f, lit, absm=0, neg=0) -> bool:
        if '_f64' not in n:
            return False
        d = f['vdst']
        a = lambda k: self.src_d(f[f'src{k}'], lit, absm >> k & 1, neg >> k & 1)
        if n == 'v_cvt_f32_f64':
            self.vset(d, f'U((float){a(0)})')
            return True
        exprs = {
            'v_cvt_f64_f32': lambda: f'(double){self.src_f(f["src0"], lit, absm & 1, neg & 1)}',
            'v_cvt_f64_i32': lambda: f'(double)S({self.src_u(f["src0"], lit)})',
            'v_cvt_f64_u32': lambda: f'(double){self.src_u(f["src0"], lit)}',
            'v_mul_f64': lambda: f'{a(0)} * {a(1)}',
            'v_add_f64': lambda: f'{a(0)} + {a(1)}',
            'v_fma_f64': lambda: f'fma({a(0)}, {a(1)}, {a(2)})',
            # SM5 has no double reciprocal: the hardware one is approximate too
            # (the compiler refines it with fma steps).
            'v_rcp_f64': lambda: f'(double)rcp((float){a(0)})',
            'v_max_f64': lambda: f'max({a(0)}, {a(1)})',
            'v_min_f64': lambda: f'min({a(0)}, {a(1)})',
        }
        if n not in exprs:
            raise Unsupported(n)
        self.vreg(d + 1)
        self.emit(f'{{ uint dlo, dhi; asuint({exprs[n]()}, dlo, dhi); '
                  f'v{d} = exec ? dlo : v{d}; v{d + 1} = exec ? dhi : v{d + 1}; }}')
        return True

    def op_vop1(self, i, n, f, lit):
        if n == 'v_nop':
            return
        if self.f64_op(n, f, lit):
            return
        if n == 'v_readfirstlane_b32':
            self.sset(f['vdst'], self.src_u(f['src0'], lit))
            return
        expr = self.valu(n, lambda k: self.src_u(f['src0'], lit), lambda k: self.src_f(f['src0'], lit),
                         f'v{f["vdst"]}', None)
        self.vset(f['vdst'], expr)

    def op_vop2(self, i, n, f, lit):
        s0 = lambda k: self.src_u(f['src0'], lit) if k == 0 else self.vreg(f['vsrc1'])
        s0f = lambda k: self.src_f(f['src0'], lit) if k == 0 else f'F({self.vreg(f["vsrc1"])})'
        d = f['vdst']
        if n == 'v_cndmask_b32':
            self.vset(d, f'(vcc ? {self.vreg(f["vsrc1"])} : {self.src_u(f["src0"], lit)})')
            return
        if n in ('v_add_i32', 'v_sub_i32', 'v_subrev_i32', 'v_addc_u32', 'v_subb_u32', 'v_subbrev_u32'):
            self.carry_op(n, s0(0), s0(1), d, 106, 'vcc')
            return
        if n == 'v_readlane_b32':
            self.sset(d, s0(0))
            return
        if n == 'v_writelane_b32':
            self.vset(d, s0(0))
            return
        self.vset(d, self.valu(n, s0, s0f, f'v{d}', f'0x{lit:08x}u' if lit is not None else None))

    def carry_op(self, n, a, b, d, sdst, cin):
        ci = f'({cin} ? 1u : 0u)'
        if n == 'v_add_i32':
            r, c = f'{a} + {b}', f'(({a} + {b}) < {a})'
        elif n == 'v_sub_i32':
            r, c = f'{a} - {b}', f'({b} > {a})'
        elif n == 'v_subrev_i32':
            r, c = f'{b} - {a}', f'({a} > {b})'
        elif n == 'v_addc_u32':
            r, c = f'{a} + {b} + {ci}', f'((({a} + {b}) < {a}) || (({a} + {b} + {ci}) < ({a} + {b})))'
        elif n == 'v_subb_u32':
            r, c = f'{a} - {b} - {ci}', f'(({b} > {a}) || (({a} - {b}) < {ci}))'
        else:  # v_subbrev_u32
            r, c = f'{b} - {a} - {ci}', f'(({a} > {b}) || (({b} - {a}) < {ci}))'
        # Carry first: the destination may also be a source.
        self.emit(f'{{ bool cout = exec && {c}; {self.vreg(d)} = exec ? ({r}) : v{d};')
        if sdst == 106:
            self.emit('vcc = cout; }')
        elif sdst < 104:
            self.masks.add(sdst)
            self.emit(f'k{sdst} = cout; }}')
        else:
            self.emit('}')
    def op_vopc(self, i, n, f, lit):
        a_u, b_u = self.src_u(f['src0'], lit), self.vreg(f['vsrc1'])
        a_f, b_f = self.src_f(f['src0'], lit), f'F({b_u})'
        self.write_cmp(n, self.cmp_expr(n, a_u, b_u, a_f, b_f))

    def op_vop3(self, i, n, f, lit):
        absm, neg = f.get('abs', 0), f['neg']
        su = lambda k: self.src_u(f[f'src{k}'], None)
        sf = lambda k: self.src_f(f[f'src{k}'], None, absm >> k & 1, neg >> k & 1)
        if n.startswith('v_cmp'):
            self.write_cmp(n, self.cmp_expr(n, su(0), su(1), sf(0), sf(1)), f['vdst'])
            return
        if self.f64_op(n, f, None, absm, neg):
            return
        d = f['vdst']
        if n == 'v_cndmask_b32':
            self.vset(d, f'({self.mask(f["src2"])} ? {su(1)} : {su(0)})')
            return
        if n in ('v_add_i32', 'v_sub_i32', 'v_subrev_i32', 'v_addc_u32', 'v_subb_u32', 'v_subbrev_u32'):
            cin = self.mask(f['src2']) if n in ('v_addc_u32', 'v_subb_u32', 'v_subbrev_u32') else 'false'
            self.carry_op(n, su(0), su(1), d, f['sdst'], cin)
            return
        if n in ('v_div_scale_f32',):
            self.vset(d, su(0))
            if f['sdst'] in (106,) or f['sdst'] < 104:
                self.set_mask(f['sdst'], 'false')
            return
        if n == 'v_readlane_b32':
            self.sset(d, su(0))
            return
        if n == 'v_readfirstlane_b32':
            self.sset(d, su(0))
            return
        if n == 'v_mov_b32' and (absm & 1 or neg & 1):  # float modifiers on a move
            self.vset(d, f'U({sf(0)})')
            return
        expr = self.valu(n, su, sf, f'v{d}', None)
        if f.get('clamp') or f['omod']:
            fe = f'F({expr})'
            fe = {0: fe, 1: f'({fe} * 2.0f)', 2: f'({fe} * 4.0f)', 3: f'({fe} * 0.5f)'}[f['omod']]
            if f.get('clamp'):
                fe = f'saturate({fe})'
            expr = f'U({fe})'
        self.vset(d, expr)

    def op_vintrp(self, i, n, f, lit):
        attr, chan = f['attr'], 'xyzw'[f['chan']]
        self.attrs.add(attr)
        if n == 'v_interp_p1_f32':
            return  # p2 produces the full interpolated value
        self.vset(f['vdst'], f'U(input.attr{attr}.{chan})')

    def emit_fetch(self):
        """Replaces the fetch-shader call: each input semantic k is read from
        vertex buffer k through its V# (stride, format, swizzle) into the
        VGPRs listed in the shader object's semantic table."""
        if not self.info.semantics:
            raise Unsupported('vertex shader without a semantic table')
        for k, (sem, vgpr, count) in enumerate(self.info.semantics):
            buf = self.binding('raw', f'vertex{k}:sem{sem}')
            self.emit(f'{{ uint4 vb = vsharp[{k}]; uint nf = (vb.w >> 12) & 7u; '
                      f'uint4 r = FetchFormat({buf.name}, (vb.x & 3u) + input.vid * ((vb.y >> 16) & 0x3fffu), '
                      f'(vb.w >> 15) & 15u, nf);')
            for c in range(count):
                self.emit(f'{self.vreg(vgpr + c)} = SelComp(r, (vb.w >> {3 * c}) & 7u, nf);')
            self.emit('}')

    def op_exp(self, i, n, f, lit):
        tgt, en = f['tgt'], f['en']
        regs = f['vsrc']
        if self.info.stage == 'vertex':
            for r in regs:
                self.vreg(r)
            comps = ', '.join(f'F(v{r})' for r in regs)
            if f['compr']:
                comps = (f'f16tof32(v{regs[0]}), f16tof32(v{regs[0]} >> 16), f16tof32(v{regs[1]}), '
                         f'f16tof32(v{regs[1]} >> 16)')
            if tgt == 12:
                self.exports[12] = 4
                self.emit(f'o.pos = float4({comps});')
            elif 32 <= tgt <= 63:
                self.exports[tgt] = 4
                self.emit(f'o.param{tgt - 32} = float4({comps});')
            # pos1..3 (clip/cull distances, point size) are not used by these draws yet.
            return
        if tgt == 9:  # null export (kill / no colour)
            if f['done']:
                self.emit('if (!exec) discard;')
            return
        if tgt <= 7:
            if f['compr']:
                # Packed 16-bit export: decode by the target's SPI_SHADER_COL_FORMAT
                # (4 = FP16, 5 = UNORM16, 6 = SNORM16, 7 = UINT16, 8 = SINT16).
                fmt = (self.info.col_format >> (4 * tgt)) & 0xF
                halves = [f'(v{regs[0]} & 0xffffu)', f'(v{regs[0]} >> 16)', f'(v{regs[1]} & 0xffffu)',
                          f'(v{regs[1]} >> 16)']
                if fmt == 5:
                    comps = [f'float({h}) / 65535.0f' for h in halves]
                elif fmt == 6:
                    comps = [f'max(float(int({h} << 16) >> 16) / 32767.0f, -1.0f)' for h in halves]
                elif fmt == 7:
                    comps = [f'float({h})' for h in halves]
                elif fmt == 8:
                    comps = [f'float(int({h} << 16) >> 16)' for h in halves]
                else:
                    comps = [f'f16tof32({h})' for h in halves]
            else:
                comps = [f'F(v{r})' for r in regs]
            for r in regs:
                self.vreg(r)
            self.exports[tgt] = 4
            if f['done']:
                self.emit('if (!exec) discard;')
            self.emit(f'o.mrt{tgt} = float4({", ".join(comps)});')
            return
        if tgt == 8:  # mrtz: depth in x
            self.exports[8] = 1
            self.emit(f'o.depth = F(v{regs[0]});')
            return
        raise Unsupported(f'export target {tgt} in pixel shader')

    def op_mimg(self, i, n, f, lit):
        base = n[len('image_'):]
        dmask = f['dmask']
        va = f['vaddr']
        tex_key = self.desc_key(f['srsrc'], 8)
        array = bool(f['da'])
        if base.startswith('sample') or base.startswith('gather4'):
            smp_key = self.desc_key(f['ssamp'], 4)
            tex = self.binding('texture', tex_key, array)
            mods = base.split('_')[1:]
            smp = self.binding('sampler_cmp' if 'c' in mods else 'sampler', smp_key)
            k = va
            offset = bias = cmp = None
            if 'o' in mods:
                offset = k
                k += 1
            if 'b' in mods:
                bias = k
                k += 1
            if 'c' in mods:
                cmp = k
                k += 1
            ddx = ddy = None
            if 'd' in mods or 'cd' in mods:
                ddx, ddy = (k, k + 1), (k + 2, k + 3)
                k += 4
            ncoord = 3 if array or tex_key in self.info.volumes else 2
            coords = [f'F(v{k + c})' for c in range(ncoord)]
            for c in range(ncoord):
                self.vreg(k + c)
            uv = f'float{ncoord}({", ".join(coords)})'
            k += ncoord
            lod = None
            if 'l' in mods or 'cl' in mods:
                lod = k
            off = ''
            if offset is not None:
                texel = f'int2(BfeI(v{offset}, 0u, 6u), BfeI(v{offset}, 8u, 6u))'
                if base.startswith('gather4'):
                    off = f', {texel}'  # SM5 gathers take programmable offsets
                else:
                    # Sample offsets must be literals in SM5: shift the coordinate
                    # by whole texels of mip 0 instead.
                    dims = 'uint dw, dh, de, dl;' if array else 'uint dw, dh, dl;'
                    args = 'dw, dh, de, dl' if array else 'dw, dh, dl'
                    self.emit(f'{{ {dims} {tex.name}.GetDimensions(0u, {args}); '
                              f'tofs = float2({texel}) / float2(dw, dh); }}')
                    c0 = k - ncoord
                    rest = f', F(v{c0 + 2})' if array else ''
                    uv = f'float{ncoord}(F(v{c0}) + tofs.x, F(v{c0 + 1}) + tofs.y{rest})'
            if base.startswith('gather4'):
                # Gather returns one channel (dmask selects it) of the 2x2 footprint.
                chan = 'Red Green Blue Alpha'.split()[(dmask & -dmask).bit_length() - 1]
                if cmp is not None:
                    call = f'{tex.name}.GatherCmp({smp.name}, {uv}, F(v{cmp}){off})'
                else:
                    call = f'{tex.name}.Gather{chan}({smp.name}, {uv}{off})'
                self.emit(f'{{ float4 t = {call};')
                # GCN orders the footprint (-,+), (+,+), (+,-), (-,-) like HLSL's Gather.
                for c in range(4):
                    self.emit(f'{self.vreg(f["vdata"] + c)} = exec ? U(t.{"xyzw"[c]}) : v{f["vdata"] + c};')
                self.emit('}')
                return
            if cmp is not None:
                if 'lz' in mods or 'l' in mods:  # SM5 has no explicit-LOD compare: use level 0
                    call = f'{tex.name}.SampleCmpLevelZero({smp.name}, {uv}, F(v{cmp}){off})'
                else:
                    call = f'{tex.name}.SampleCmp({smp.name}, {uv}, F(v{cmp}){off})'
                self.emit(f'{{ float4 t = {call}.xxxx;')
                out = 0
                for c in range(4):
                    if dmask >> c & 1:
                        self.emit(f'{self.vreg(f["vdata"] + out)} = exec ? U(t.x) : v{f["vdata"] + out};')
                        out += 1
                self.emit('}')
                return
            if 'l' in mods:
                call = f'{tex.name}.SampleLevel({smp.name}, {uv}, F(v{lod}){off})'
            elif 'lz' in mods:
                call = f'{tex.name}.SampleLevel({smp.name}, {uv}, 0.0f{off})'
            elif 'b' in mods:
                call = f'{tex.name}.SampleBias({smp.name}, {uv}, F(v{bias}){off})'
            elif ddx is not None:
                call = (f'{tex.name}.SampleGrad({smp.name}, {uv}, float2(F(v{ddx[0]}), F(v{ddx[1]})), '
                        f'float2(F(v{ddy[0]}), F(v{ddy[1]})){off})')
            else:
                call = f'{tex.name}.Sample({smp.name}, {uv}{off})'
            self.emit(f'{{ float4 t = {call};')
            out = 0
            for c in range(4):
                if dmask >> c & 1:
                    self.emit(f'{self.vreg(f["vdata"] + out)} = exec ? U(t.{"xyzw"[c]}) : v{f["vdata"] + out};')
                    out += 1
            self.emit('}')
            return
        if base in ('load', 'load_mip'):
            tex = self.binding('texture', tex_key, array)
            n_c = 3 if array else 2
            coords = ', '.join(f'S(v{va + c})' for c in range(n_c))
            mip = f'S(v{va + n_c})' if base == 'load_mip' else '0'
            for c in range(n_c + (1 if base == 'load_mip' else 0)):
                self.vreg(va + c)
            self.emit(f'{{ float4 t = {tex.name}.Load(int{n_c + 1}({coords}, {mip}));')
            out = 0
            for c in range(4):
                if dmask >> c & 1:
                    self.emit(f'{self.vreg(f["vdata"] + out)} = exec ? U(t.{"xyzw"[c]}) : v{f["vdata"] + out};')
                    out += 1
            self.emit('}')
            return
        if base == 'get_resinfo':
            tex = self.binding('texture', tex_key, array)
            self.emit(f'{{ uint w, h, l{", e" if array else ""}; {tex.name}.GetDimensions(v{va}, w, h{", e" if array else ""}, l);')
            vals = ['w', 'h', 'e' if array else '1u', 'l']
            out = 0
            for c in range(4):
                if dmask >> c & 1:
                    self.emit(f'{self.vreg(f["vdata"] + out)} = exec ? {vals[c]} : v{f["vdata"] + out};')
                    out += 1
            self.emit('}')
            return
        if base in ('store', 'store_mip'):
            uav = self.binding('uav', tex_key, array)
            n_c = 3 if array else 2
            coords = ', '.join(f'v{va + c}' for c in range(n_c))
            for c in range(n_c):
                self.vreg(va + c)
            comps, out = [], 0
            for c in range(4):
                if dmask >> c & 1:
                    comps.append(f'F({self.vreg(f["vdata"] + out)})')
                    out += 1
                else:
                    comps.append('0.0f')
            self.emit(f'if (exec) {uav.name}[uint{n_c}({coords})] = float4({", ".join(comps)});')
            return
        raise Unsupported(f'image_{base}')

    def op_mubuf(self, i, n, f, lit):
        if n in ('buffer_wbinvl1', 'buffer_wbinvl1_vol'):
            return
        key = self.desc_key(f['srsrc'], 4)
        raw = self.binding('raw', key)
        sr = f['srsrc']
        stride = f'((s{sr + 1} >> 16) & 0x3fffu)'
        addr = f'{self.src_u(f["soffset"], None)} + {f["offset"]}u'
        va = f['vaddr']
        if f['idxen'] and f['offen']:
            addr += f' + v{va} * {stride} + v{va + 1}'
            self.vreg(va + 1)
        elif f['idxen']:
            addr += f' + v{va} * {stride}'
            self.vreg(va)
        elif f['offen']:
            addr += f' + v{va}'
            self.vreg(va)
        m = {'buffer_load_dword': 1, 'buffer_load_dwordx2': 2, 'buffer_load_dwordx3': 3, 'buffer_load_dwordx4': 4,
             'buffer_load_format_x': 1, 'buffer_load_format_xy': 2, 'buffer_load_format_xyz': 3,
             'buffer_load_format_xyzw': 4}
        if n in m and n.startswith('buffer_load_format'):
            # Format and swizzle come from the V# at run time.
            w3 = f's{sr + 3}'
            self.emit(f'{{ uint a = {addr}; uint nf = ({w3} >> 12) & 7u; '
                      f'uint4 r = FetchFormat({raw.name}, a, ({w3} >> 15) & 15u, nf);')
            for c in range(m[n]):
                self.emit(f'{self.vreg(f["vdata"] + c)} = exec ? SelComp(r, ({w3} >> {3 * c}) & 7u, nf) '
                          f': v{f["vdata"] + c};')
            self.emit('}')
            return
        if n in m:
            self.emit(f'{{ uint a = {addr};')
            for c in range(m[n]):
                self.emit(f'{self.vreg(f["vdata"] + c)} = exec ? {raw.name}.Load(a + {4 * c}u) : v{f["vdata"] + c};')
            self.emit('}')
            return
        stores = {'buffer_store_dword': 1, 'buffer_store_dwordx2': 2, 'buffer_store_dwordx3': 3,
                  'buffer_store_dwordx4': 4, 'buffer_store_format_x': 1, 'buffer_store_format_xy': 2,
                  'buffer_store_format_xyz': 3, 'buffer_store_format_xyzw': 4}
        if n in stores:
            # Format stores are written as raw dwords (exact for 32-bit formats).
            self.stored_keys.add(key)
            body = ' '.join(f'{raw.name}.Store(a + {4 * c}u, {self.vreg(f["vdata"] + c)});'
                            for c in range(stores[n]))
            self.emit(f'if (exec) {{ uint a = {addr}; {body} }}')
            return
        raise Unsupported(n)

    def op_mtbuf(self, i, n, f, lit):
        count = {'tbuffer_load_format_x': 1, 'tbuffer_load_format_xy': 2, 'tbuffer_load_format_xyz': 3,
                 'tbuffer_load_format_xyzw': 4}.get(n)
        if count is None:
            raise Unsupported(n)
        key = self.desc_key(f['srsrc'], 4)
        raw = self.binding('raw', key)
        sr, va = f['srsrc'], f['vaddr']
        addr = f'{self.src_u(f["soffset"], None)} + {f["offset"]}u'
        stride = f'((s{sr + 1} >> 16) & 0x3fffu)'
        if f['idxen'] and f['offen']:
            addr += f' + {self.vreg(va)} * {stride} + {self.vreg(va + 1)}'
        elif f['idxen']:
            addr += f' + {self.vreg(va)} * {stride}'
        elif f['offen']:
            addr += f' + {self.vreg(va)}'
        # Format is in the instruction; the swizzle still comes from the V#.
        self.emit(f'{{ uint a = {addr}; uint4 r = FetchFormat({raw.name}, a, {f["dfmt"]}u, {f["nfmt"]}u);')
        for c in range(count):
            self.emit(f'{self.vreg(f["vdata"] + c)} = exec ? SelComp(r, (s{sr + 3} >> {3 * c}) & 7u, {f["nfmt"]}u) '
                      f': v{f["vdata"] + c};')
        self.emit('}')

    def op_ds(self, i, n, f, lit):
        """Local data share (compute groupshared memory, byte addressed)."""
        if f.get('gds'):
            raise Unsupported('GDS')
        self.uses_lds = True
        a = self.vreg(f['addr'])
        d0, d1, dst = f['data0'], f['data1'], f['vdst']
        off = f['offset0'] | (f['offset1'] << 8)
        idx = f'(({a} + {off}u) >> 2)'
        if n in ('ds_write_b32', 'ds_write_b64', 'ds_write_b96', 'ds_write_b128'):
            count = {'b32': 1, 'b64': 2, 'b96': 3, 'b128': 4}[n.split('_')[-1]]
            body = ' '.join(f'lds[{idx} + {k}u] = {self.vreg(d0 + k)};' for k in range(count))
            self.emit(f'if (exec) {{ {body} }}')
        elif n in ('ds_write2_b32', 'ds_write2st64_b32', 'ds_write2_b64', 'ds_write2st64_b64'):
            unit = (8 if 'b64' in n else 4) * (64 if 'st64' in n else 1)
            words = 2 if 'b64' in n else 1
            i0 = f'(({a} + {f["offset0"] * unit}u) >> 2)'
            i1 = f'(({a} + {f["offset1"] * unit}u) >> 2)'
            body = ' '.join(f'lds[{i0} + {k}u] = {self.vreg(d0 + k)};' for k in range(words))
            body += ' ' + ' '.join(f'lds[{i1} + {k}u] = {self.vreg(d1 + k)};' for k in range(words))
            self.emit(f'if (exec) {{ {body} }}')
        elif n in ('ds_read_b32', 'ds_read_b64', 'ds_read_b96', 'ds_read_b128'):
            count = {'b32': 1, 'b64': 2, 'b96': 3, 'b128': 4}[n.split('_')[-1]]
            for k in range(count):
                self.vset(dst + k, f'lds[{idx} + {k}u]')
        elif n in ('ds_read2_b32', 'ds_read2st64_b32', 'ds_read2_b64', 'ds_read2st64_b64'):
            unit = (8 if 'b64' in n else 4) * (64 if 'st64' in n else 1)
            words = 2 if 'b64' in n else 1
            i0 = f'(({a} + {f["offset0"] * unit}u) >> 2)'
            i1 = f'(({a} + {f["offset1"] * unit}u) >> 2)'
            # Read both before writing (destinations may overlap the address).
            self.emit(f'{{ uint r[4]; ' + ' '.join(f'r[{k}] = lds[{i0} + {k}u];' for k in range(words)) + ' ' +
                      ' '.join(f'r[{words + k}] = lds[{i1} + {k}u];' for k in range(words)))
            for k in range(2 * words):
                self.vset(dst + k, f'r[{k}]')
            self.emit('}')
        else:
            atomic = {'add': 'InterlockedAdd', 'min': 'InterlockedMin', 'max': 'InterlockedMax',
                      'and': 'InterlockedAnd', 'or': 'InterlockedOr', 'xor': 'InterlockedXor',
                      'wrxchg': 'InterlockedExchange'}
            op = n.split('_')[1]
            if op not in atomic:
                raise Unsupported(n)
            # LDS is a uint array: signed min/max match unsigned for the
            # non-negative values (depths, counts) these shaders use.
            if '_rtn_' in n:
                self.emit(f'if (exec) {{ uint old; {atomic[op]}(lds[{idx}], {self.vreg(d0)}, old); '
                          f'{self.vreg(dst)} = old; }}')
            else:
                self.emit(f'if (exec) {atomic[op]}(lds[{idx}], {self.vreg(d0)});')

    # ------------------------------------------------------------ output --
    def scalar_names(self, body: list) -> list:
        used = {int(m) for m in re.findall(r'\bs(\d+)\b', '\n'.join(body))}
        used |= set(range(min(self.info.user_sgprs, 16)))
        return sorted(used)

    def assemble(self, body: list) -> str:
        out = [PRELUDE, _rw_fetch(),
               'uint MulHiU(uint a, uint b) { uint lo, hi; '
               'uint a0 = a & 0xffffu, a1 = a >> 16, b0 = b & 0xffffu, b1 = b >> 16; '
               'uint m = a1 * b0 + ((a0 * b0) >> 16); uint n = a0 * b1 + (m & 0xffffu); '
               'return a1 * b1 + (m >> 16) + (n >> 16); }',
               'bool ClassMask(float x, uint m) { return false; }',
               'cbuffer UserData : register(b0) { uint4 user_sgpr[4]; };']
        manifest = []
        for b in sorted(self.bindings.values(), key=lambda b: (b.kind, b.slot)):
            if b.kind == 'texture' and b.key in self.info.volumes:
                out.append(f'Texture3D<float4> {b.name} : register(t{b.slot});')
            elif b.kind == 'texture':
                out.append(f'Texture2D{"Array" if b.array else ""}<float4> {b.name} : register(t{b.slot});')
            elif b.kind == 'sampler':
                out.append(f'SamplerState {b.name} : register(s{b.slot});')
            elif b.kind == 'sampler_cmp':
                out.append(f'SamplerComparisonState {b.name} : register(s{b.slot});')
            elif b.kind == 'uav':
                out.append(f'RWTexture2D{"Array" if b.array else ""}<float4> {b.name} : register(u{b.slot});')
            elif b.kind == 'rwraw':
                out.append(f'RWByteAddressBuffer {b.name} : register(u{b.slot});')
            else:
                out.append(f'ByteAddressBuffer {b.name} : register(t{b.slot});')
            manifest.append({'kind': b.kind, 'key': b.key, 'slot': b.slot, 'array': b.array, 'loc': _location(b.key)})
        if self.info.stage == 'vertex':
            return self.assemble_vs(out, body, manifest)
        if self.info.stage == 'compute':
            return self.assemble_cs(out, body, manifest)
        out.append('struct PSIn {')
        out.append('    float4 pos : SV_Position;')
        out.extend(self.interface('attr', self.attrs))
        out.append('    bool front : SV_IsFrontFace;')
        out.append('};')
        out.append('struct PSOut {')
        for t in sorted(k for k in self.exports if k <= 7):
            out.append(f'    float4 mrt{t} : SV_Target{t};')
        if 8 in self.exports:
            out.append('    float depth : SV_Depth;')
        if not self.exports:
            out.append('    float4 mrt0 : SV_Target0;')
        out.append('};')
        out.append('PSOut main(PSIn input) {')
        out.append('    PSOut o = (PSOut)0;')
        out.append('    bool exec = true, vcc = false, scc = false;')
        out.append('    float tmp_e; float2 tofs = 0;')
        if self.masks:
            out.append('    bool ' + ', '.join(f'k{m} = false' for m in sorted(self.masks)) + ';')
        out.append('    uint m0 = 0u, vcc_lo = 0u, vcc_hi = 0u;')
        out.append('    uint ' + ', '.join([f's{k} = 0u' for k in self.scalar_names(body)] or ['s_unused = 0u']) + ';')
        out.append('    uint ' + ', '.join(f'v{k} = 0u' for k in range(self.max_v + 1)) + ';')
        for k in range(min(self.info.user_sgprs, 16)):
            out.append(f'    s{k} = user_sgpr[{k // 4}].{"xyzw"[k % 4]};')
        # Initial VGPRs from SPI_PS_INPUT_ADDR: i/j pairs, then position etc.
        sizes = [2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1]
        reg = 0
        for bit, size in enumerate(sizes):
            if self.info.input_addr >> bit & 1:
                if 8 <= bit <= 11 and reg <= self.max_v:
                    out.append(f'    v{reg} = U(input.pos.{"xyzw"[bit - 8]});')
                elif bit == 12 and reg <= self.max_v:
                    out.append(f'    v{reg} = input.front ? 1u : 0u;')
                reg += size
        out.extend('    ' + line for line in body)
        out.append('    return o;')
        out.append('}')
        return '// manifest: ' + json.dumps(manifest) + '\n' + '\n'.join(out) + '\n'

    def assemble_cs(self, out: list, body: list, manifest: list) -> str:
        r2 = self.info.rsrc2
        lds_dwords = max(((r2 >> 15) & 0x1FF) * 128, 64)  # LDS_SIZE in 128-dword units
        if self.uses_lds:
            out.append(f'groupshared uint lds[{lds_dwords}];')
        x, y, z = self.info.threads
        out.append(f'[numthreads({x}, {y}, {z})]')
        out.append('void main(uint3 tid : SV_GroupThreadID, uint3 gid : SV_GroupID) {')
        out.append('    bool exec = true, vcc = false, scc = false;')
        out.append('    float tmp_e; float2 tofs = 0;')
        if self.masks:
            out.append('    bool ' + ', '.join(f'k{m} = false' for m in sorted(self.masks)) + ';')
        out.append('    uint m0 = 0u, vcc_lo = 0u, vcc_hi = 0u;')
        user = min(self.info.user_sgprs, 16)
        names = set(self.scalar_names(body)) | set(range(user + 3))
        out.append('    uint ' + ', '.join([f's{k} = 0u' for k in sorted(names)] or ['s_unused = 0u']) + ';')
        out.append('    uint ' + ', '.join(f'v{k} = 0u' for k in range(max(self.max_v, 2) + 1)) + ';')
        for k in range(user):
            out.append(f'    s{k} = user_sgpr[{k // 4}].{"xyzw"[k % 4]};')
        # After the user SGPRs: enabled thread-group ids (TGID_X/Y/Z_EN, bits 7..9).
        reg = user
        for bit, comp in ((7, 'x'), (8, 'y'), (9, 'z')):
            if r2 >> bit & 1:
                out.append(f'    s{reg} = gid.{comp};')
                reg += 1
        # Thread ids in v0.. (TIDIG_COMP_CNT, bits 11..12).
        for c in range(((r2 >> 11) & 3) + 1):
            out.append(f'    v{c} = tid.{"xyz"[c]};')
        out.extend('    ' + line for line in body)
        out.append('}')
        return '// manifest: ' + json.dumps(manifest) + '\n' + '\n'.join(out) + '\n'

    def assemble_vs(self, out: list, body: list, manifest: list) -> str:
        out.append('cbuffer VertexBuffers : register(b1) { uint4 vsharp[16]; };')
        out.append('struct VSIn { uint vid : SV_VertexID; uint iid : SV_InstanceID; };')
        out.append('struct VSOut {')
        out.append('    float4 pos : SV_Position;')
        out.extend(self.interface('param', [t - 32 for t in self.exports if t >= 32]))
        out.append('};')
        out.append('VSOut main(VSIn input) {')
        out.append('    VSOut o = (VSOut)0;')
        out.append('    bool exec = true, vcc = false, scc = false;')
        out.append('    float tmp_e; float2 tofs = 0;')
        if self.masks:
            out.append('    bool ' + ', '.join(f'k{m} = false' for m in sorted(self.masks)) + ';')
        out.append('    uint m0 = 0u, vcc_lo = 0u, vcc_hi = 0u;')
        out.append('    uint ' + ', '.join([f's{k} = 0u' for k in self.scalar_names(body)] or ['s_unused = 0u']) + ';')
        out.append('    uint ' + ', '.join(f'v{k} = 0u' for k in range(max(self.max_v, 3) + 1)) + ';')
        for k in range(min(self.info.user_sgprs, 16)):
            out.append(f'    s{k} = user_sgpr[{k // 4}].{"xyzw"[k % 4]};')
        # Hardware VS inputs: v0 = vertex index, v3 = instance index.
        out.append('    v0 = input.vid; v3 = input.iid;')
        out.extend('    ' + line for line in body)
        out.append('    return o;')
        out.append('}')
        manifest.append({'kind': 'vertex_semantics', 'semantics': self.info.semantics})
        return '// manifest: ' + json.dumps(manifest) + '\n' + '\n'.join(out) + '\n'


# ----------------------------------------------------------------- driver --

def compile_hlsl(source: str, target='ps_5_0', fast=False):
    """Compiles with d3dcompiler_47.dll; returns (ok, message). `fast` skips
    optimisation (enough to validate syntax and types)."""
    dll = ctypes.WinDLL('d3dcompiler_47.dll')
    blob, errors = ctypes.c_void_p(), ctypes.c_void_p()
    src = source.encode()
    flags = (1 << 2) if fast else 0  # D3DCOMPILE_SKIP_OPTIMIZATION
    hr = dll.D3DCompile(src, ctypes.c_size_t(len(src)), b'gcn.hlsl', None, None, b'main', target.encode(),
                        ctypes.c_uint(flags), ctypes.c_uint(0), ctypes.byref(blob), ctypes.byref(errors))
    message = ''
    for b in (blob, errors):
        if b.value:
            vtbl = ctypes.cast(ctypes.cast(b, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
            if b is errors:
                ptr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vtbl[3])(b)
                size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vtbl[4])(b)
                message = ctypes.string_at(ptr, size).decode(errors='replace')
            ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vtbl[2])(b)
    return hr >= 0, message


def stage_shaders(path: str, stage: str):
    import xpps_shader as xs
    raw = open(path, 'rb').read()
    out = []
    for sh, ins, err in xs.analyse(path, raw):
        if err or xs.stage_of(ins) != stage:
            continue
        out.append((sh, raw[sh.code_start:sh.code_end]))
    return out, raw


def _semantic_table(words) -> list:
    """VS: after the 5 registers come a header (input count, output count),
    a usage table of unknown length, then one word per input semantic
    (semantic, first VGPR, components, 0). The semantic run is found as the
    first run of `count` such words whose VGPRs start at v4 and ascend."""
    count = words[5] & 0xFF
    if count == 0:
        return []
    for j in range(7, len(words) - count):
        run = []
        for w in words[j:j + count]:
            sem, vgpr, comps, zero = w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF, w >> 24
            if zero or not 1 <= comps <= 4 or (run and vgpr < run[-1][1] + run[-1][2]):
                break
            run.append((sem, vgpr, comps))
        if len(run) == count and run[0][1] == 4:
            return run
    return []


def shader_infos(raw: bytes, path: str) -> dict:
    """Code file offset -> PsInfo, from the registers that follow each code
    pointer in the shader objects."""
    import xpps_pack as xp
    pk = xp.load(path)
    infos = {}
    for site in pk.reloc_groups.get(4, []):
        sec = pk.section_at(site)
        if sec is None or sec.type != 11:
            continue
        tgt = (pk.u64(site) & 0xFFFFFFFFFF) + pk.data_start
        words = struct.unpack_from('<64I', raw, pk.data_start + site + 8)
        user = (words[1] >> 1) & 0x1F
        infos[tgt] = {
            'pixel': PsInfo(input_addr=words[5] or 0x2, user_sgprs=user, stage='pixel', col_format=words[3]),
            'vertex': PsInfo(user_sgprs=user, stage='vertex', semantics=_semantic_table(words),
                             outputs=(words[5] >> 8) & 0xFF),
        }
    # Compute shader objects (type-12 sections): RSRC1, RSRC2, NUM_THREAD_X/Y/Z.
    for site in pk.reloc_groups.get(4, []):
        sec = pk.section_at(site)
        if sec is None or sec.type != 12:
            continue
        tgt = (pk.u64(site) & 0xFFFFFFFFFF) + pk.data_start
        words = struct.unpack_from('<6I', raw, pk.data_start + site + 8)
        infos.setdefault(tgt, {})['compute'] = PsInfo(
            user_sgprs=(words[1] >> 1) & 0x1F, stage='compute', rsrc2=words[1],
            threads=tuple(max(1, w) for w in words[2:5]))
    return infos


def info_for(infos: dict, sh, stage: str) -> PsInfo:
    entry = infos.get(sh.code_start)
    return entry[stage] if entry and stage in entry else PsInfo(stage=stage)


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    path = argv[1]
    stage = 'vertex' if '--vertex' in argv else 'compute' if '--compute' in argv else 'pixel'
    argv = [a for a in argv if a not in ('--vertex', '--compute')]
    shaders, raw = stage_shaders(path, 'compute/other' if stage == 'compute' else stage)
    infos = shader_infos(raw, path)
    if stage == 'compute':  # only code with a compute shader object
        shaders = [(sh, code) for sh, code in shaders if 'compute' in infos.get(sh.code_start, {})]
    target = {'vertex': 'vs_5_0', 'compute': 'cs_5_0'}.get(stage, 'ps_5_0')
    if argv[2] == '--check':
        limit = int(argv[3]) if len(argv) > 3 else len(shaders)
        import collections
        reasons = collections.Counter()
        ok = translated = 0
        for sh, code in shaders[:limit]:
            try:
                hlsl = Translator(code, info_for(infos, sh, stage)).translate()
            except Unsupported as e:
                reasons['unsupported: ' + str(e).split(' at ')[0]] += 1
                continue
            except Exception as e:  # translator bug
                reasons[f'bug: {type(e).__name__}: {e}'[:90]] += 1
                continue
            translated += 1
            good, msg = compile_hlsl(hlsl, target, fast=True)
            if good:
                ok += 1
            else:
                first = next((l for l in msg.splitlines() if 'error' in l), msg[:200])
                reasons['compile: ' + first.split(': ', 2)[-1][:80]] += 1
        print(f'{min(limit, len(shaders))} {stage} shaders: {translated} translated, {ok} compiled with fxc')
        for r, c in reasons.most_common(25):
            print(f'  {c:4d}  {r}')
        return 0
    sh, code = shaders[int(argv[2])]
    hlsl = Translator(code, info_for(infos, sh, stage)).translate()
    if len(argv) > 3:
        with open(argv[3], 'w') as f:
            f.write(hlsl)
    else:
        print(hlsl)
    good, msg = compile_hlsl(hlsl, target)
    print('// fxc:', 'OK' if good else msg[:2000], file=sys.stderr)
    return 0

if __name__ == '__main__':
    sys.exit(main(sys.argv))

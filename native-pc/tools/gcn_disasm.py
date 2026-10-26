"""GCN (Sea Islands / GCN2, the PS4 GPU) instruction decoder.

Written from AMD's public "Sea Islands Series Instruction Set Architecture"
reference. Decodes the game's compiled shader binaries into instructions
with named opcodes and operands; this is the front end for translating the
game's own shaders to HLSL.

    python tools/gcn_disasm.py <file> 0x<code offset> <length>
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass, field


def _table(pairs: str) -> dict:
    out = {}
    for item in pairs.split():
        num, name = item.split(':')
        out[int(num)] = name
    return out


SOP2 = _table("""0:s_add_u32 1:s_sub_u32 2:s_add_i32 3:s_sub_i32 4:s_addc_u32 5:s_subb_u32 6:s_min_i32
7:s_min_u32 8:s_max_i32 9:s_max_u32 10:s_cselect_b32 11:s_cselect_b64 14:s_and_b32 15:s_and_b64 16:s_or_b32
17:s_or_b64 18:s_xor_b32 19:s_xor_b64 20:s_andn2_b32 21:s_andn2_b64 22:s_orn2_b32 23:s_orn2_b64 24:s_nand_b32
25:s_nand_b64 26:s_nor_b32 27:s_nor_b64 28:s_xnor_b32 29:s_xnor_b64 30:s_lshl_b32 31:s_lshl_b64 32:s_lshr_b32
33:s_lshr_b64 34:s_ashr_i32 35:s_ashr_i64 36:s_bfm_b32 37:s_bfm_b64 38:s_mul_i32 39:s_bfe_u32 40:s_bfe_i32
41:s_bfe_u64 42:s_bfe_i64 43:s_cbranch_g_fork 44:s_absdiff_i32""")
SOPK = _table("""0:s_movk_i32 2:s_cmovk_i32 3:s_cmpk_eq_i32 4:s_cmpk_lg_i32 5:s_cmpk_gt_i32 6:s_cmpk_ge_i32
7:s_cmpk_lt_i32 8:s_cmpk_le_i32 9:s_cmpk_eq_u32 10:s_cmpk_lg_u32 11:s_cmpk_gt_u32 12:s_cmpk_ge_u32
13:s_cmpk_lt_u32 14:s_cmpk_le_u32 15:s_addk_i32 16:s_mulk_i32 17:s_cbranch_i_fork 18:s_getreg_b32
19:s_setreg_b32 21:s_setreg_imm32_b32""")
SOP1 = _table("""3:s_mov_b32 4:s_mov_b64 5:s_cmov_b32 6:s_cmov_b64 7:s_not_b32 8:s_not_b64 9:s_wqm_b32
10:s_wqm_b64 11:s_brev_b32 12:s_brev_b64 13:s_bcnt0_i32_b32 14:s_bcnt0_i32_b64 15:s_bcnt1_i32_b32
16:s_bcnt1_i32_b64 17:s_ff0_i32_b32 18:s_ff0_i32_b64 19:s_ff1_i32_b32 20:s_ff1_i32_b64 21:s_flbit_i32_b32
22:s_flbit_i32_b64 23:s_flbit_i32 24:s_flbit_i32_i64 25:s_sext_i32_i8 26:s_sext_i32_i16 27:s_bitset0_b32
28:s_bitset0_b64 29:s_bitset1_b32 30:s_bitset1_b64 31:s_getpc_b64 32:s_setpc_b64 33:s_swappc_b64
34:s_rfe_b64 36:s_and_saveexec_b64 37:s_or_saveexec_b64 38:s_xor_saveexec_b64 39:s_andn2_saveexec_b64
40:s_orn2_saveexec_b64 41:s_nand_saveexec_b64 42:s_nor_saveexec_b64 43:s_xnor_saveexec_b64
44:s_quadmask_b32 45:s_quadmask_b64 46:s_movrels_b32 47:s_movrels_b64 48:s_movreld_b32 49:s_movreld_b64
50:s_cbranch_join 52:s_abs_i32 53:s_mov_fed_b32""")
SOPC = _table("""0:s_cmp_eq_i32 1:s_cmp_lg_i32 2:s_cmp_gt_i32 3:s_cmp_ge_i32 4:s_cmp_lt_i32 5:s_cmp_le_i32
6:s_cmp_eq_u32 7:s_cmp_lg_u32 8:s_cmp_gt_u32 9:s_cmp_ge_u32 10:s_cmp_lt_u32 11:s_cmp_le_u32
12:s_bitcmp0_b32 13:s_bitcmp1_b32 14:s_bitcmp0_b64 15:s_bitcmp1_b64 16:s_setvskip""")
SOPP = _table("""0:s_nop 1:s_endpgm 2:s_branch 4:s_cbranch_scc0 5:s_cbranch_scc1 6:s_cbranch_vccz
7:s_cbranch_vccnz 8:s_cbranch_execz 9:s_cbranch_execnz 10:s_barrier 11:s_setkill 12:s_waitcnt 13:s_sethalt
14:s_sleep 15:s_setprio 16:s_sendmsg 17:s_sendmsghalt 18:s_trap 19:s_icache_inv 20:s_incperflevel
21:s_decperflevel 22:s_ttracedata 23:s_cbranch_cdbgsys 24:s_cbranch_cdbguser 25:s_cbranch_cdbgsys_or_user
26:s_cbranch_cdbgsys_and_user""")
SMRD = _table("""0:s_load_dword 1:s_load_dwordx2 2:s_load_dwordx4 3:s_load_dwordx8 4:s_load_dwordx16
8:s_buffer_load_dword 9:s_buffer_load_dwordx2 10:s_buffer_load_dwordx4 11:s_buffer_load_dwordx8
12:s_buffer_load_dwordx16 29:s_dcache_inv_vol 30:s_memtime 31:s_dcache_inv""")
VOP2 = _table("""0:v_cndmask_b32 1:v_readlane_b32 2:v_writelane_b32 3:v_add_f32 4:v_sub_f32 5:v_subrev_f32
6:v_mac_legacy_f32 7:v_mul_legacy_f32 8:v_mul_f32 9:v_mul_i32_i24 10:v_mul_hi_i32_i24 11:v_mul_u32_u24
12:v_mul_hi_u32_u24 13:v_min_legacy_f32 14:v_max_legacy_f32 15:v_min_f32 16:v_max_f32 17:v_min_i32
18:v_max_i32 19:v_min_u32 20:v_max_u32 21:v_lshr_b32 22:v_lshrrev_b32 23:v_ashr_i32 24:v_ashrrev_i32
25:v_lshl_b32 26:v_lshlrev_b32 27:v_and_b32 28:v_or_b32 29:v_xor_b32 30:v_bfm_b32 31:v_mac_f32
32:v_madmk_f32 33:v_madak_f32 34:v_bcnt_u32_b32 35:v_mbcnt_lo_u32_b32 36:v_mbcnt_hi_u32_b32 37:v_add_i32
38:v_sub_i32 39:v_subrev_i32 40:v_addc_u32 41:v_subb_u32 42:v_subbrev_u32 43:v_ldexp_f32
44:v_cvt_pkaccum_u8_f32 45:v_cvt_pknorm_i16_f32 46:v_cvt_pknorm_u16_f32 47:v_cvt_pkrtz_f16_f32
48:v_cvt_pk_u16_u32 49:v_cvt_pk_i16_i32""")
VOP1 = _table("""0:v_nop 1:v_mov_b32 2:v_readfirstlane_b32 3:v_cvt_i32_f64 4:v_cvt_f64_i32 5:v_cvt_f32_i32
6:v_cvt_f32_u32 7:v_cvt_u32_f32 8:v_cvt_i32_f32 9:v_mov_fed_b32 10:v_cvt_f16_f32 11:v_cvt_f32_f16
12:v_cvt_rpi_i32_f32 13:v_cvt_flr_i32_f32 14:v_cvt_off_f32_i4 15:v_cvt_f32_f64 16:v_cvt_f64_f32
17:v_cvt_f32_ubyte0 18:v_cvt_f32_ubyte1 19:v_cvt_f32_ubyte2 20:v_cvt_f32_ubyte3 21:v_cvt_u32_f64
22:v_cvt_f64_u32 23:v_trunc_f64 24:v_ceil_f64 25:v_rndne_f64 26:v_floor_f64 32:v_fract_f32 33:v_trunc_f32
34:v_ceil_f32 35:v_rndne_f32 36:v_floor_f32 37:v_exp_f32 38:v_log_clamp_f32 39:v_log_f32
40:v_rcp_clamp_f32 41:v_rcp_legacy_f32 42:v_rcp_f32 43:v_rcp_iflag_f32 44:v_rsq_clamp_f32
45:v_rsq_legacy_f32 46:v_rsq_f32 47:v_rcp_f64 48:v_rcp_clamp_f64 49:v_rsq_f64 50:v_rsq_clamp_f64
51:v_sqrt_f32 52:v_sqrt_f64 53:v_sin_f32 54:v_cos_f32 55:v_not_b32 56:v_bfrev_b32 57:v_ffbh_u32
58:v_ffbl_b32 59:v_ffbh_i32 60:v_frexp_exp_i32_f64 61:v_frexp_mant_f64 62:v_fract_f64
63:v_frexp_exp_i32_f32 64:v_frexp_mant_f32 65:v_clrexcp 66:v_movreld_b32 67:v_movrels_b32
68:v_movrelsd_b32 69:v_log_legacy_f32 70:v_exp_legacy_f32""")
VOP3_ONLY = _table("""320:v_mad_legacy_f32 321:v_mad_f32 322:v_mad_i32_i24 323:v_mad_u32_u24 324:v_cubeid_f32
325:v_cubesc_f32 326:v_cubetc_f32 327:v_cubema_f32 328:v_bfe_u32 329:v_bfe_i32 330:v_bfi_b32 331:v_fma_f32
332:v_fma_f64 333:v_lerp_u8 334:v_alignbit_b32 335:v_alignbyte_b32 336:v_mullit_f32 337:v_min3_f32
338:v_min3_i32 339:v_min3_u32 340:v_max3_f32 341:v_max3_i32 342:v_max3_u32 343:v_med3_f32 344:v_med3_i32
345:v_med3_u32 346:v_sad_u8 347:v_sad_hi_u8 348:v_sad_u16 349:v_sad_u32 350:v_cvt_pk_u8_f32
351:v_div_fixup_f32 352:v_div_fixup_f64 353:v_lshl_b64 354:v_lshr_b64 355:v_ashr_i64 356:v_add_f64
357:v_mul_f64 358:v_min_f64 359:v_max_f64 360:v_ldexp_f64 361:v_mul_lo_u32 362:v_mul_hi_u32
363:v_mul_lo_i32 364:v_mul_hi_i32 365:v_div_scale_f32 366:v_div_scale_f64 367:v_div_fmas_f32
368:v_div_fmas_f64 369:v_msad_u8 370:v_qsad_pk_u16_u8 371:v_mqsad_pk_u16_u8 372:v_trig_preop_f64
373:v_mqsad_u32_u8 374:v_mad_u64_u32 375:v_mad_i64_i32""")
MUBUF = _table("""0:buffer_load_format_x 1:buffer_load_format_xy 2:buffer_load_format_xyz
3:buffer_load_format_xyzw 4:buffer_store_format_x 5:buffer_store_format_xy 6:buffer_store_format_xyz
7:buffer_store_format_xyzw 8:buffer_load_ubyte 9:buffer_load_sbyte 10:buffer_load_ushort
11:buffer_load_sshort 12:buffer_load_dword 13:buffer_load_dwordx2 14:buffer_load_dwordx4
15:buffer_load_dwordx3 24:buffer_store_byte 26:buffer_store_short 28:buffer_store_dword
29:buffer_store_dwordx2 30:buffer_store_dwordx4 31:buffer_store_dwordx3 48:buffer_atomic_swap
49:buffer_atomic_cmpswap 50:buffer_atomic_add 51:buffer_atomic_sub 53:buffer_atomic_smin
54:buffer_atomic_umin 55:buffer_atomic_smax 56:buffer_atomic_umax 57:buffer_atomic_and 58:buffer_atomic_or
59:buffer_atomic_xor 60:buffer_atomic_inc 61:buffer_atomic_dec 112:buffer_wbinvl1_vol 113:buffer_wbinvl1""")
MTBUF = _table("""0:tbuffer_load_format_x 1:tbuffer_load_format_xy 2:tbuffer_load_format_xyz
3:tbuffer_load_format_xyzw 4:tbuffer_store_format_x 5:tbuffer_store_format_xy 6:tbuffer_store_format_xyz
7:tbuffer_store_format_xyzw""")
MIMG = _table("""0:image_load 1:image_load_mip 2:image_load_pck 3:image_load_pck_sgn 4:image_load_mip_pck
5:image_load_mip_pck_sgn 8:image_store 9:image_store_mip 10:image_store_pck 11:image_store_mip_pck
14:image_get_resinfo 15:image_atomic_swap 16:image_atomic_cmpswap 17:image_atomic_add 18:image_atomic_sub
20:image_atomic_smin 21:image_atomic_umin 22:image_atomic_smax 23:image_atomic_umax 24:image_atomic_and
25:image_atomic_or 26:image_atomic_xor 27:image_atomic_inc 28:image_atomic_dec 32:image_sample
33:image_sample_cl 34:image_sample_d 35:image_sample_d_cl 36:image_sample_l 37:image_sample_b
38:image_sample_b_cl 39:image_sample_lz 40:image_sample_c 41:image_sample_c_cl 42:image_sample_c_d
43:image_sample_c_d_cl 44:image_sample_c_l 45:image_sample_c_b 46:image_sample_c_b_cl 47:image_sample_c_lz
48:image_sample_o 49:image_sample_cl_o 50:image_sample_d_o 51:image_sample_d_cl_o 52:image_sample_l_o
53:image_sample_b_o 54:image_sample_b_cl_o 55:image_sample_lz_o 56:image_sample_c_o 57:image_sample_c_cl_o
58:image_sample_c_d_o 59:image_sample_c_d_cl_o 60:image_sample_c_l_o 61:image_sample_c_b_o
62:image_sample_c_b_cl_o 63:image_sample_c_lz_o 64:image_gather4 65:image_gather4_cl 66:image_gather4_l
67:image_gather4_b 68:image_gather4_b_cl 69:image_gather4_lz 70:image_gather4_c 71:image_gather4_c_cl
72:image_gather4_c_l 73:image_gather4_c_b 74:image_gather4_c_b_cl 75:image_gather4_c_lz 76:image_gather4_o
77:image_gather4_cl_o 78:image_gather4_l_o 79:image_gather4_b_o 80:image_gather4_b_cl_o
81:image_gather4_lz_o 82:image_gather4_c_o 83:image_gather4_c_cl_o 84:image_gather4_c_l_o
85:image_gather4_c_b_o 86:image_gather4_c_b_cl_o 87:image_gather4_c_lz_o 96:image_get_lod
104:image_sample_cd 105:image_sample_cd_cl 106:image_sample_c_cd 107:image_sample_c_cd_cl
108:image_sample_cd_o 109:image_sample_cd_cl_o 110:image_sample_c_cd_o 111:image_sample_c_cd_cl_o""")
DS = _table("""0:ds_add_u32 1:ds_sub_u32 2:ds_rsub_u32 3:ds_inc_u32 4:ds_dec_u32 5:ds_min_i32 6:ds_max_i32
7:ds_min_u32 8:ds_max_u32 9:ds_and_b32 10:ds_or_b32 11:ds_xor_b32 12:ds_mskor_b32 13:ds_write_b32
14:ds_write2_b32 15:ds_write2st64_b32 16:ds_cmpst_b32 17:ds_cmpst_f32 18:ds_min_f32 19:ds_max_f32
30:ds_write_b8 31:ds_write_b16 32:ds_add_rtn_u32 33:ds_sub_rtn_u32 34:ds_rsub_rtn_u32 35:ds_inc_rtn_u32
36:ds_dec_rtn_u32 37:ds_min_rtn_i32 38:ds_max_rtn_i32 39:ds_min_rtn_u32 40:ds_max_rtn_u32 41:ds_and_rtn_b32
42:ds_or_rtn_b32 43:ds_xor_rtn_b32 44:ds_mskor_rtn_b32 45:ds_wrxchg_rtn_b32 48:ds_cmpst_rtn_b32 53:ds_swizzle_b32
54:ds_read_b32 55:ds_read2_b32 56:ds_read2st64_b32 57:ds_read_i8 58:ds_read_u8 59:ds_read_i16
60:ds_read_u16 61:ds_consume 62:ds_append 77:ds_write_b64 78:ds_write2_b64 79:ds_write2st64_b64
118:ds_read_b64 119:ds_read2_b64 120:ds_read2st64_b64 222:ds_write_b96 223:ds_write_b128 254:ds_read_b96
255:ds_read_b128""")
VINTRP = {0: 'v_interp_p1_f32', 1: 'v_interp_p2_f32', 2: 'v_interp_mov_f32'}

_CMP = ['f', 'lt', 'eq', 'le', 'gt', 'lg', 'ge', 'o', 'u', 'nge', 'nlg', 'ngt', 'nle', 'neq', 'nlt', 'tru']
_ICMP = ['f', 'lt', 'eq', 'le', 'gt', 'ne', 'ge', 't']


def _vopc_name(op: int) -> str | None:
    if op < 128:
        group, cond = divmod(op, 16)
        kinds = ['v_cmp_{}_f32', 'v_cmpx_{}_f32', 'v_cmp_{}_f64', 'v_cmpx_{}_f64',
                 'v_cmps_{}_f32', 'v_cmpsx_{}_f32', 'v_cmps_{}_f64', 'v_cmpsx_{}_f64']
        return kinds[group].format(_CMP[cond])
    special = {136: 'v_cmp_class_f32', 152: 'v_cmpx_class_f32', 168: 'v_cmp_class_f64', 184: 'v_cmpx_class_f64'}
    if op in special:
        return special[op]
    group, cond = divmod(op - 128, 16)
    if cond >= 8:
        return None
    kinds = ['v_cmp_{}_i32', 'v_cmpx_{}_i32', 'v_cmp_{}_i64', 'v_cmpx_{}_i64',
             'v_cmp_{}_u32', 'v_cmpx_{}_u32', 'v_cmp_{}_u64', 'v_cmpx_{}_u64']
    return kinds[group].format(_ICMP[cond]) if group < len(kinds) else None


def vop3_name(op: int) -> str | None:
    if op < 256:
        return _vopc_name(op)
    if op < 320:
        return VOP2.get(op - 256)
    if op < 384:
        return VOP3_ONLY.get(op)
    return VOP1.get(op - 384)


_INLINE_FLOATS = {240: '0.5', 241: '-0.5', 242: '1.0', 243: '-1.0', 244: '2.0', 245: '-2.0', 246: '4.0',
                  247: '-4.0'}
_SPECIAL = {106: 'vcc_lo', 107: 'vcc_hi', 108: 'tba_lo', 109: 'tba_hi', 110: 'tma_lo', 111: 'tma_hi',
            124: 'm0', 126: 'exec_lo', 127: 'exec_hi', 251: 'vccz', 252: 'execz', 253: 'scc',
            254: 'lds_direct'}


def operand(code: int, literal: int | None = None) -> str:
    """Name of a 9-bit source operand (8-bit scalar fields use the low range)."""
    if code < 104:
        return f's{code}'
    if code in _SPECIAL:
        return _SPECIAL[code]
    if 112 <= code <= 123:
        return f'ttmp{code - 112}'
    if code == 128:
        return '0'
    if 129 <= code <= 192:
        return str(code - 128)
    if 193 <= code <= 208:
        return str(-(code - 192))
    if code in _INLINE_FLOATS:
        return _INLINE_FLOATS[code]
    if code == 255:
        return f'0x{literal:08x}' if literal is not None else 'lit'
    if code >= 256:
        return f'v{code - 256}'
    return f'?{code}'


@dataclass
class Instruction:
    offset: int
    encoding: str
    op: int
    name: str
    words: tuple
    fields: dict = field(default_factory=dict)
    literal: int | None = None

    @property
    def size(self) -> int:
        return 4 * len(self.words) + (4 if self.literal is not None else 0)

    def text(self) -> str:
        f = self.fields
        lit = self.literal
        e = self.encoding
        if e == 'SOP2':
            args = [operand(f['sdst']), operand(f['ssrc0'], lit), operand(f['ssrc1'], lit)]
        elif e == 'SOPK':
            args = [operand(f['sdst']), f"0x{f['simm16']:04x}"]
        elif e == 'SOP1':
            args = [operand(f['sdst']), operand(f['ssrc0'], lit)]
        elif e == 'SOPC':
            args = [operand(f['ssrc0'], lit), operand(f['ssrc1'], lit)]
        elif e == 'SOPP':
            args = [] if self.name in ('s_endpgm', 's_barrier') else [f"0x{f['simm16']:04x}"]
        elif e == 'SMRD':
            off = (f"0x{f['offset']:x}" if f['imm'] else
                   (f'0x{lit:x}' if lit is not None else operand(f['offset'])))
            args = [f"s[{f['sdst']}]", f"s[{f['sbase']}:{f['sbase'] + 1}]", off]
        elif e in ('VOP2', 'VOP1', 'VOPC'):
            args = ([] if e == 'VOPC' else [f"v{f['vdst']}"]) + [operand(f['src0'], lit)]
            if 'vsrc1' in f:
                args.append(f"v{f['vsrc1']}")
            if self.name in ('v_madmk_f32', 'v_madak_f32'):
                args.append(f'0x{lit:08x}')
        elif e == 'VOP3':
            srcs = [operand(f['src0']), operand(f['src1']), operand(f['src2'])]
            for i in range(3):
                if f['neg'] >> i & 1:
                    srcs[i] = '-' + srcs[i]
                if f.get('abs', 0) >> i & 1:
                    srcs[i] = f'|{srcs[i]}|'
            dst = [f"v{f['vdst']}"] if not self.name.startswith('v_cmp') else [operand(f['vdst'])]
            if 'sdst' in f:
                dst.append(operand(f['sdst']))
            args = dst + srcs
        elif e == 'VINTRP':
            args = [f"v{f['vdst']}", f"v{f['vsrc']}", f"attr{f['attr']}.{'xyzw'[f['chan']]}"]
        elif e == 'EXP':
            args = [f"tgt{f['tgt']}", f"en=0x{f['en']:x}", *(f'v{v}' for v in f['vsrc'])]
            if f['done']:
                args.append('done')
            if f['compr']:
                args.append('compr')
        elif e in ('MUBUF', 'MTBUF'):
            args = [f"v{f['vdata']}", f"v{f['vaddr']}", f"s[{f['srsrc']}:{f['srsrc'] + 3}]", operand(f['soffset']),
                    f"offset:{f['offset']}"] + [k for k in ('offen', 'idxen') if f[k]]
        elif e == 'MIMG':
            args = [f"v{f['vdata']}", f"v{f['vaddr']}", f"s[{f['srsrc']}:{f['srsrc'] + 7}]",
                    f"s[{f['ssamp']}:{f['ssamp'] + 3}]", f"dmask:0x{f['dmask']:x}"]
        elif e == 'DS':
            args = [f"v{f['vdst']}", f"v{f['addr']}", f"v{f['data0']}", f"off:{f['offset0']},{f['offset1']}"]
        else:
            args = [str(f)]
        return f'{self.name} ' + ', '.join(args)


class DecodeError(Exception):
    pass


def decode_one(code: bytes, pos: int) -> Instruction:
    w = struct.unpack_from('<I', code, pos)[0]

    def need_literal(*srcs):
        return any(s == 255 for s in srcs)

    def lit_at(n_words):
        return struct.unpack_from('<I', code, pos + 4 * n_words)[0]

    if w >> 23 == 0x17D:  # SOP1
        f = dict(sdst=(w >> 16) & 0x7F, op=(w >> 8) & 0xFF, ssrc0=w & 0xFF)
        name = SOP1.get(f['op'])
        lit = lit_at(1) if need_literal(f['ssrc0']) else None
        enc = 'SOP1'
    elif w >> 23 == 0x17E:  # SOPC
        f = dict(op=(w >> 16) & 0x7F, ssrc1=(w >> 8) & 0xFF, ssrc0=w & 0xFF)
        name = SOPC.get(f['op'])
        lit = lit_at(1) if need_literal(f['ssrc0'], f['ssrc1']) else None
        enc = 'SOPC'
    elif w >> 23 == 0x17F:  # SOPP
        f = dict(op=(w >> 16) & 0x7F, simm16=w & 0xFFFF)
        name, lit, enc = SOPP.get(f['op']), None, 'SOPP'
    elif w >> 28 == 0xB:  # SOPK
        f = dict(op=(w >> 23) & 0x1F, sdst=(w >> 16) & 0x7F, simm16=w & 0xFFFF)
        name = SOPK.get(f['op'])
        lit = lit_at(1) if name == 's_setreg_imm32_b32' else None
        enc = 'SOPK'
    elif w >> 30 == 0x2:  # SOP2
        f = dict(op=(w >> 23) & 0x7F, sdst=(w >> 16) & 0x7F, ssrc1=(w >> 8) & 0xFF, ssrc0=w & 0xFF)
        name = SOP2.get(f['op'])
        lit = lit_at(1) if need_literal(f['ssrc0'], f['ssrc1']) else None
        enc = 'SOP2'
    elif w >> 27 == 0x18:  # SMRD
        f = dict(op=(w >> 22) & 0x1F, sdst=(w >> 15) & 0x7F, sbase=((w >> 9) & 0x3F) * 2, imm=(w >> 8) & 1,
                 offset=w & 0xFF)
        name = SMRD.get(f['op'])
        lit = lit_at(1) if (not f['imm'] and f['offset'] == 255) else None
        enc = 'SMRD'
    elif w >> 25 == 0x3F:  # VOP1
        f = dict(vdst=(w >> 17) & 0xFF, op=(w >> 9) & 0xFF, src0=w & 0x1FF)
        name = VOP1.get(f['op'])
        lit = lit_at(1) if need_literal(f['src0']) else None
        enc = 'VOP1'
    elif w >> 25 == 0x3E:  # VOPC
        f = dict(op=(w >> 17) & 0xFF, vsrc1=(w >> 9) & 0xFF, src0=w & 0x1FF)
        name = _vopc_name(f['op'])
        lit = lit_at(1) if need_literal(f['src0']) else None
        enc = 'VOPC'
    elif w >> 31 == 0:  # VOP2
        f = dict(op=(w >> 25) & 0x3F, vdst=(w >> 17) & 0xFF, vsrc1=(w >> 9) & 0xFF, src0=w & 0x1FF)
        name = VOP2.get(f['op'])
        lit = lit_at(1) if (need_literal(f['src0']) or name in ('v_madmk_f32', 'v_madak_f32')) else None
        enc = 'VOP2'
    else:
        top6 = w >> 26
        if pos + 8 > len(code) and top6 != 0x32:
            raise DecodeError(f'truncated 64-bit instruction at 0x{pos:x}')
        w1 = struct.unpack_from('<I', code, pos + 4)[0] if pos + 8 <= len(code) else 0
        lit = None
        if top6 == 0x32:  # VINTRP (32-bit)
            f = dict(vdst=(w >> 18) & 0xFF, op=(w >> 16) & 3, attr=(w >> 10) & 0x3F, chan=(w >> 8) & 3,
                     vsrc=w & 0xFF)
            name, enc = VINTRP.get(f['op']), 'VINTRP'
            if name is None:
                raise DecodeError(f'bad VINTRP at 0x{pos:x}')
            return Instruction(pos, enc, f['op'], name, (w,), f)
        if top6 == 0x34:  # VOP3
            op = (w >> 17) & 0x1FF
            f = dict(op=op, vdst=w & 0xFF, src0=w1 & 0x1FF, src1=(w1 >> 9) & 0x1FF, src2=(w1 >> 18) & 0x1FF,
                     omod=(w1 >> 27) & 3, neg=(w1 >> 29) & 7)
            name = vop3_name(op)
            if name in ('v_add_i32', 'v_sub_i32', 'v_subrev_i32', 'v_addc_u32', 'v_subb_u32', 'v_subbrev_u32',
                        'v_div_scale_f32', 'v_div_scale_f64', 'v_mad_u64_u32', 'v_mad_i64_i32'):
                f['sdst'] = (w >> 8) & 0x7F  # VOP3b
            else:
                f['abs'] = (w >> 8) & 7
                f['clamp'] = (w >> 11) & 1
            enc = 'VOP3'
        elif top6 == 0x36:  # DS
            f = dict(offset0=w & 0xFF, offset1=(w >> 8) & 0xFF, gds=(w >> 17) & 1, op=(w >> 18) & 0xFF,
                     addr=w1 & 0xFF, data0=(w1 >> 8) & 0xFF, data1=(w1 >> 16) & 0xFF, vdst=(w1 >> 24) & 0xFF)
            name, enc = DS.get(f['op'], f"ds_op{f['op']}"), 'DS'
        elif top6 in (0x38, 0x3A):  # MUBUF / MTBUF
            f = dict(offset=w & 0xFFF, offen=(w >> 12) & 1, idxen=(w >> 13) & 1, glc=(w >> 14) & 1,
                     addr64=(w >> 15) & 1, vaddr=w1 & 0xFF, vdata=(w1 >> 8) & 0xFF, srsrc=((w1 >> 16) & 0x1F) * 4,
                     slc=(w1 >> 22) & 1, tfe=(w1 >> 23) & 1, soffset=(w1 >> 24) & 0xFF)
            if top6 == 0x38:
                f['op'] = (w >> 18) & 0x7F
                f['lds'] = (w >> 16) & 1
                name, enc = MUBUF.get(f['op']), 'MUBUF'
            else:
                f['op'] = (w >> 16) & 7
                f['dfmt'] = (w >> 19) & 0xF
                f['nfmt'] = (w >> 23) & 7
                name, enc = MTBUF.get(f['op']), 'MTBUF'
        elif top6 == 0x3C:  # MIMG
            f = dict(dmask=(w >> 8) & 0xF, unorm=(w >> 12) & 1, glc=(w >> 13) & 1, da=(w >> 14) & 1,
                     r128=(w >> 15) & 1, tfe=(w >> 16) & 1, lwe=(w >> 17) & 1, op=(w >> 18) & 0x7F,
                     slc=(w >> 25) & 1, vaddr=w1 & 0xFF, vdata=(w1 >> 8) & 0xFF, srsrc=((w1 >> 16) & 0x1F) * 4,
                     ssamp=((w1 >> 21) & 0x1F) * 4)
            name, enc = MIMG.get(f['op']), 'MIMG'
        elif top6 == 0x3E:  # EXP
            f = dict(en=w & 0xF, tgt=(w >> 4) & 0x3F, compr=(w >> 10) & 1, done=(w >> 11) & 1, vm=(w >> 12) & 1,
                     vsrc=tuple((w1 >> (8 * i)) & 0xFF for i in range(4)), op=0)
            name, enc = 'exp', 'EXP'
        else:
            raise DecodeError(f'unknown encoding 0x{w:08x} at 0x{pos:x}')
        if name is None:
            raise DecodeError(f"unknown {enc} opcode {f['op']} at 0x{pos:x}")
        return Instruction(pos, enc, f['op'], name, (w, w1), f, lit)
    if name is None:
        raise DecodeError(f"unknown {enc} opcode {f['op']} at 0x{pos:x} (0x{w:08x})")
    return Instruction(pos, enc, f['op'], name, (w,), f, lit)


def decode(code: bytes) -> list[Instruction]:
    """Decodes the whole buffer; a shader may contain several s_endpgm
    (early exits), the last one ends the code."""
    out, pos = [], 0
    while pos < len(code):
        ins = decode_one(code, pos)
        out.append(ins)
        pos += ins.size
    return out


def main(argv):
    if len(argv) != 4:
        print(__doc__)
        return 2
    with open(argv[1], 'rb') as f:
        raw = f.read()
    start, length = int(argv[2], 0), int(argv[3], 0)
    for ins in decode(raw[start:start + length]):
        print(f'{ins.offset:6x}: {ins.text()}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

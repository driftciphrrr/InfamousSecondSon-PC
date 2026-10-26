"""Builds the native runtime's cache of the game's own shaders.

For every draw record's material in the given packs: resolve the shader
object (local or imported), take its main pass (first VS/PS pair), translate
both stages with tools/gcn_to_hlsl.py and compile them with fxc. Output is
derived from your game files and goes to a local folder outside the
repository (default %LOCALAPPDATA%\\InfamousNative\\shader_cache):

  shaders/<hash>.hlsl   translated source
  shaders/<hash>.cso    compiled bytecode (vs_5_0 / ps_5_0)
  shaders/<hash>.bind   bindings for the runtime (plain text, see below)
  packs/<pack>.materials   "<material data offset hex> <vs hash> <ps hash> [<shadow vs> <shadow ps>]"

The shadow pair is the pass of type SHADOW_PASS_TYPE (the depth-only caster
program; RESEARCH_NOTES "Sun shadow mask"), when the object has one.

.bind lines:
  stage vertex|pixel
  user_sgprs <n>
  binding <texture|sampler|sampler_cmp|raw> <register> <location|-> <array 0/1>
  usage <type> <api slot> <location> <flags>
  semantic <semantic> <first vgpr> <components>      (vertex shaders)

    python tools/build_shader_cache.py <cache dir> <pack.xpps>... [--out DIR] [--jobs N]
"""
from __future__ import annotations

import concurrent.futures
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import gcn_to_hlsl as tr  # noqa: E402
import xpps_material as mt  # noqa: E402
import xpps_mesh as xm  # noqa: E402
import xpps_pack as xp  # noqa: E402


def default_out() -> str:
    return os.path.join(os.environ.get('LOCALAPPDATA', os.path.expanduser('~')), 'InfamousNative', 'shader_cache')


def code_of(pk, code_off: int) -> bytes:
    """Shader code at a data offset: up to the end of the last s_endpgm
    before its OrbShdr footer."""
    raw, ds = pk.raw, pk.data_start
    foot = raw.find(b'OrbShdr', ds + code_off)
    length = struct.unpack_from('<I', raw, foot + 8)[0] >> 8
    end = raw.rfind(struct.pack('<I', 0xBF810000), 0, foot) + 4
    return raw[end - length:end]


def stage_info(pk, stage: mt.Stage, kind: str):
    words = struct.unpack_from('<64I', pk.raw, pk.data_start + stage.code_site + 8)
    user = (words[1] >> 1) & 0x1F
    if kind == 'pixel':
        # Usage entries follow the register block and run until the input
        # semantic pairs (first invalid entry).
        usage = mt.parse_usage(words, 11, 60)
        # Input semantics follow the usage entries: one u16 per interpolant
        # (SPI_PS_IN_CONTROL.NUM_INTERP), low byte = semantic.
        count, at = words[6] & 0x3F, 11 + len(usage)
        halves = [(words[at + i // 2] >> (16 * (i % 2))) & 0xFFFF for i in range(count) if at + i // 2 < len(words)]
        return tr.PsInfo(input_addr=words[5] or 0x2, user_sgprs=user, stage='pixel', col_format=words[3],
                         io_semantics=tuple(h & 0xFF for h in halves)), usage
    sem = tr._semantic_table(words)
    # Usage entries run from word 7 to the semantic table.
    first_sem = next((j for j in range(7, 60) if sem and words[j] == (sem[0][0] | sem[0][1] << 8 | sem[0][2] << 16)),
                     7)
    usage = mt.parse_usage(words, 7, first_sem)
    # Output semantics follow the input semantic table: one u16 per exported
    # parameter, low byte = semantic, high byte = parameter index.
    outputs = (words[5] >> 8) & 0xFF
    at = first_sem + len(sem)
    halves = [(words[at + i // 2] >> (16 * (i % 2))) & 0xFFFF for i in range(outputs) if at + i // 2 < len(words)]
    by_param = {h >> 8: h & 0xFF for h in halves}
    io = tuple(by_param.get(p, 0x0f + p) for p in range(outputs)) if sem else ()
    return tr.PsInfo(user_sgprs=user, stage='vertex', semantics=sem, outputs=outputs, io_semantics=io), usage


def compile_bytes(source: str, target: str):
    import ctypes
    dll = ctypes.WinDLL('d3dcompiler_47.dll')
    blob, errors = ctypes.c_void_p(), ctypes.c_void_p()
    src = source.encode()
    hr = dll.D3DCompile(src, ctypes.c_size_t(len(src)), b'gcn.hlsl', None, None, b'main', target.encode(),
                        ctypes.c_uint(1 << 14), ctypes.c_uint(0), ctypes.byref(blob), ctypes.byref(errors))
    out, msg = None, ''
    for b in (blob, errors):
        if not b.value:
            continue
        vtbl = ctypes.cast(ctypes.cast(b, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
        ptr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vtbl[3])(b)
        size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vtbl[4])(b)
        data = ctypes.string_at(ptr, size)
        if b is blob:
            out = data
        else:
            msg = data.decode(errors='replace')
        ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vtbl[2])(b)
    return (out if hr >= 0 else None), msg


def compile_job(args):
    path_hlsl, path_cso, target = args
    if os.path.exists(path_cso):
        return path_cso, True, ''
    with open(path_hlsl) as f:
        code, msg = compile_bytes(f.read(), target)
    if code is None:
        return path_cso, False, msg[:300]
    with open(path_cso, 'wb') as f:
        f.write(code)
    return path_cso, True, ''


def write_shader(out: str, pk, stage: mt.Stage, kind: str, jobs: list) -> str | None:
    code = code_of(pk, stage.code)
    h = hashlib.sha1(code).hexdigest()[:16]
    base = os.path.join(out, 'shaders', h)
    if not os.path.exists(base + '.bind'):
        info, usage = stage_info(pk, stage, kind)
        try:
            hlsl = tr.Translator(code, info).translate()
        except tr.Unsupported as e:
            return None
        manifest = __import__('json').loads(hlsl.split('\n', 1)[0][len('// manifest: '):])
        with open(base + '.hlsl', 'w') as f:
            f.write(hlsl)
        lines = [f'stage {kind}', f'user_sgprs {info.user_sgprs}']
        for b in manifest:
            if b.get('kind') == 'vertex_semantics':
                continue
            loc = '-' if b['loc'] is None else str(b['loc'])
            lines.append(f"binding {b['kind']} {b['slot']} {loc} {int(b['array'])}")
        lines += [f'usage {u.type} {u.slot} {u.location} {u.flags}' for u in usage]
        lines += [f'semantic {s} {v} {c}' for s, v, c in info.semantics]
        with open(base + '.bind', 'w') as f:
            f.write('\n'.join(lines) + '\n')
    jobs.append((base + '.hlsl', base + '.cso', 'vs_5_0' if kind == 'vertex' else 'ps_5_0'))
    return h


LIGHTING_ID = 0xc7cc8f984a9b099d   # tiled deferred lighting CS object id (all_shaders.xpps)
LUMINANCE_ID = 0x14cf3daeccae246b  # exposure metering CS (loaded by 0x171040, dispatched by 0x1713e0)
# The final post shader (bound by 0x1a67d0, parameters resolved by 0x1a6580):
# found by a parameter-name hash only its table holds. Pass 1 is the variant
# 0x1929c0 picks without the optional effects (index 1 of the program table).
TONEMAP_PARAM_HASH = 0x29c702a1c3eda218
TONEMAP_PASS = 1
TONEMAP_VOLUME_SLOTS = (12, 13)  # colour-grade LUTs: 3D (default 4x4x4, 0x1956d0)


def build_lighting(out: str, cache: str) -> bool:
    return build_compute(out, cache, LIGHTING_ID, 'lighting')


def build_compute(out: str, cache: str, object_id: int, name: str) -> bool:
    """Translate a compute shader of all_shaders.xpps to
    shaders/<name>.{hlsl,cso,bind}. Its object (type-12 section) has the
    id at +8 and the code pointer at +0x38."""
    path = os.path.join(cache, 'all_shaders.xpps')
    pk = xp.load(path)
    for site in pk.reloc_groups.get(4, []):
        sec = pk.section_at(site)
        if sec is None or sec.type != 12 or pk.u64(site - 0x38 + 8) != object_id:
            continue
        code = code_of(pk, pk.u64(site) & 0xFFFFFFFFFF)
        words = struct.unpack_from('<48I', pk.raw, pk.data_start + site + 8)
        usage = mt.parse_usage(words, 6, 48)
        info = tr.PsInfo(user_sgprs=(words[1] >> 1) & 0x1F, stage='compute', rsrc2=words[1],
                         threads=tuple(max(1, w) for w in words[2:5]))
        hlsl = tr.Translator(code, info).translate()
        manifest = __import__('json').loads(hlsl.split('\n', 1)[0][len('// manifest: '):])
        base = os.path.join(out, 'shaders', name)
        with open(base + '.hlsl', 'w') as f:
            f.write(hlsl)
        lines = ['stage compute', f'user_sgprs {info.user_sgprs}', 'threads ' + ' '.join(map(str, info.threads))]
        for b in manifest:
            loc = '-' if b['loc'] is None else str(b['loc'])
            lines.append(f"binding {b['kind']} {b['slot']} {loc} {int(b['array'])}")
        lines += [f'usage {u.type} {u.slot} {u.location} {u.flags}' for u in usage]
        with open(base + '.bind', 'w') as f:
            f.write('\n'.join(lines) + '\n')
        blob, msg = compile_bytes(hlsl, 'cs_5_0')
        if blob is None:
            print(f'{name} shader failed to compile:', msg[:300])
            return False
        with open(base + '.cso', 'wb') as f:
            f.write(blob)
        print(f'{name} shader: {len(code)} bytes GCN -> {base}.cso ({len(blob)} bytes)')
        return True
    print(f'{name} shader object not found')
    return False


def build_tonemap(out: str, cache: str) -> bool:
    """Translate the final post pass (exposure, contrast curve, vignette,
    filmic curve, colour-grade LUTs, dither) to shaders/tonemap_{vs,ps}.*."""
    pk = xp.load(os.path.join(cache, 'all_shaders.xpps'))
    at = bytes(pk.data).find(struct.pack('<Q', TONEMAP_PARAM_HASH))
    sec = pk.section_at(at) if at >= 0 else None
    if sec is None or sec.type != 11:
        print('tonemap shader object not found')
        return False
    stages = mt.object_stages(mt.ShaderRef(pk, sec.offset + 0x10))
    vs, ps = stages[2 * TONEMAP_PASS], stages[2 * TONEMAP_PASS + 1]
    ok = True
    for stage, kind, name in ((vs, 'vertex', 'tonemap_vs'), (ps, 'pixel', 'tonemap_ps')):
        info, usage = stage_info(pk, stage, kind)
        ext = next((u.location for u in usage if u.type == 0x1b), None)
        # Descriptor keys as the translator names them: user SGPR, or the
        # extended table (pointer in SGPR `ext`) at a byte offset.
        keys = {u.slot: (f'user{u.location}' if u.location < 16 else f'user{ext}+{(u.location - 16) * 4:#x}+0')
                for u in usage if u.type == 0 and u.flags == 3}
        if kind == 'pixel':
            info.volumes = frozenset(keys[s] for s in TONEMAP_VOLUME_SLOTS if s in keys)
        hlsl = tr.Translator(code_of(pk, stage.code), info).translate()
        manifest = __import__('json').loads(hlsl.split('\n', 1)[0][len('// manifest: '):])
        base = os.path.join(out, 'shaders', name)
        with open(base + '.hlsl', 'w') as f:
            f.write(hlsl)
        lines = [f'stage {kind}', f'user_sgprs {info.user_sgprs}']
        for b in manifest:
            if b.get('kind') == 'vertex_semantics':
                continue
            loc = '-' if b['loc'] is None else str(b['loc'])
            lines.append(f"binding {b['kind']} {b['slot']} {loc} {int(b['array'])}")
        lines += [f'usage {u.type} {u.slot} {u.location} {u.flags}' for u in usage]
        with open(base + '.bind', 'w') as f:
            f.write('\n'.join(lines) + '\n')
        blob, msg = compile_bytes(hlsl, 'vs_5_0' if kind == 'vertex' else 'ps_5_0')
        if blob is None:
            print(f'{name} failed to compile:', msg[:300])
            ok = False
            continue
        with open(base + '.cso', 'wb') as f:
            f.write(blob)
        print(f'{name}: {base}.cso ({len(blob)} bytes)')
    return ok


# Post shaders by object id (+0x18; loaded by the program table 0x44b170
# into 0x7d4bea8 + 4*idx) and pass: RESEARCH_NOTES "Bloom".
POST_SHADERS = {'bloom_bright': (0xa963f4cb205feea6, 0),   # 0x7d4c010 (pass bb038eba...), 0x1a8830
                'bloom_copy': (0x188b99e4b8e919af, 0),     # 0x7d4bed0, 0x455f00
                'bloom_blur': (0x0000637d5699fc51, 0),     # 0x7d4bf98, 0x1a78f0 (7 taps)
                'bloom_combine': (0x8f46e276d4f52d86, 0),  # 0x7d4bfa0, 0x1a7d60
                # Sun shadow resolve (0x43c600): slot 0xb8 (pass 3) for a cascade,
                # 0xba (pass 4) for the last one.
                'shadow_resolve': (0xf090e8019f3d6a5e, 3),
                'shadow_resolve_last': (0xf090e8019f3d6a5e, 4)}

# Pass types (shader object +0x90 -> passes of 0xb8 bytes, type at +0x28).
# 0x10, 0x11 and 0x12 share one depth-only program in the world materials
# checked; 0x11 is taken as the sun-shadow caster pass (bucket 0x27 is filled
# from it; the exact type -> bucket mapping is not reversed yet).
SHADOW_PASS_TYPE = 0x11


def pass_of_type(ref, ptype: int):
    pk, base = ref.pack, ref.obj - 0x10
    table, n = pk.u64(base + 0x90), pk.u64(base + 0x98)
    for i in range(n if n < 64 else 0):
        if struct.unpack_from('<I', pk.data, table + 0xb8 * i + 0x28)[0] == ptype:
            return i
    return None


def object_tables(pk, obj: int) -> list:
    """Parameter (+0xb0), declared sampler (+0xc0) and texture parameter
    (+0xd0) tables of a shader object, as .params lines."""
    lines = []
    table, n = pk.u64(obj + 0xb0), pk.u64(obj + 0xb8)
    for i in range(n if n < 64 else 0):
        h, info = struct.unpack_from('<QQ', pk.data, table + 16 * i)
        lines.append(f'param {h:016x} {(info >> 8) & 0xFF} {(info >> 16) & 0xFFFF} {info >> 32} {info & 0xFF}')
    table, n = pk.u64(obj + 0xc0), pk.u64(obj + 0xc8)
    for i in range(n if n < 16 else 0):
        slot, *words = struct.unpack_from('<5I', pk.data, table + 32 * i + 8)
        lines.append(f'sampler {slot} ' + ' '.join(f'{w:08x}' for w in words))
    table, n = pk.u64(obj + 0xd0), pk.u64(obj + 0xd8)
    for i in range(n if n < 32 else 0):
        h, info = struct.unpack_from('<QQ', pk.data, table + 16 * i)
        lines.append(f'texture {h:016x} {(info >> 24) & 0xFF}')  # T# slot
    return lines


def build_post(out: str, cache: str) -> bool:
    pk = xp.load(os.path.join(cache, 'all_shaders.xpps'))
    by_id = {pk.u64(s.offset + 0x28): s for s in pk.sections if s.type == 11}
    ok = True
    for name, (object_id, pass_index) in POST_SHADERS.items():
        sec = by_id.get(object_id)
        if sec is None:
            print(f'{name}: shader object {object_id:016x} not found')
            ok = False
            continue
        stages = mt.object_stages(mt.ShaderRef(pk, sec.offset + 0x10))
        jobs = []
        vs = write_shader(out, pk, stages[2 * pass_index], 'vertex', jobs)
        ps = write_shader(out, pk, stages[2 * pass_index + 1], 'pixel', jobs)
        for j in jobs:
            ok = compile_job(j)[1] and ok
        lines = [f'vs {vs}', f'ps {ps}'] + object_tables(pk, sec.offset + 0x10)
        with open(os.path.join(out, 'shaders', name + '.params'), 'w') as f:
            f.write('\n'.join(lines) + '\n')
        print(f'{name}: vs {vs} ps {ps}')
    return ok


# Sky packs by weather (each SKYBOX_DATA pack holds the sky's shader object,
# its material and textures; RESEARCH_NOTES "The sky").
SKY_PACKS = {'dismal': 'skydome_dismal.sprig.xpps', 'blustery': 'skydome_blustery.sprig.xpps',
             'hazy_sunset': 'skydome_hazy_sunset.sprig.xpps', 'early_morning': 'skydome_early_morning.sprig.xpps',
             'sunset_candy': 'sky_sunset_candy.sprig.xpps', 'hdr_night': 'skybox_hdr_night.sprig.xpps',
             'prototype': 'skybox_prototype_001.sprig.xpps'}
SKY_RAYS_HASH = 0xb819d74f88547222  # the sky program's view-ray parameter
SKY_PASS = 0  # pass 1 is the probe/reflection bake variant (it applies DESAT_SKY_FOR_BAKE)
# Dwords per material parameter kind (eboot table 0xaeadc0, kinds 0..17).
PARAM_KIND_DWORDS = (6, 8, 2, 4, 1, 8, 0, 1, 1, 0, 0, 3, 4, 4, 2, 1, 2, 5)


def build_sky(out: str, cache: str) -> bool:
    """For each weather's sky pack: translate the sky shader's main pass and
    write packs/sky_<weather>.sky (shader hashes, material textures, the
    material constant buffer and the material parameter values)."""
    ok = True
    for weather, name in SKY_PACKS.items():
        path = os.path.join(cache, name)
        if not os.path.exists(path):
            continue
        pk = xp.load(path)
        # The sky shader: the shader object (with a material) whose parameter
        # table has the sky's view-ray rows (0x46c990 resolves them).
        def has_sky_rays(sec):
            obj = sec.offset + 0x10
            table, n = pk.u64(obj + 0xb0), pk.u64(obj + 0xb8)
            return any(pk.u64(table + 16 * i) == SKY_RAYS_HASH for i in range(n if n < 64 else 0))
        shader = material = None
        for sec in pk.sections:
            if sec.type != 11 or not has_sky_rays(sec):
                continue
            # Its material: any record pointing at it from +0x20 (type-4 or
            # type-0 sections can hold several).
            site = next((x for x in pk.reloc_groups.get(0, []) if pk.u64(x) == sec.offset + 0x10
                         and (pk.section_at(x) or sec).type in (0, 4)), None)
            if site is not None:
                shader, material = sec, site - 0x20
                break
        if shader is None or material is None:
            print(f'{name}: sky drawn as a mesh, not decoded yet')
            continue
        stages = mt.object_stages(mt.ShaderRef(pk, shader.offset + 0x10))
        jobs = []
        vs = write_shader(out, pk, stages[2 * SKY_PASS], 'vertex', jobs)
        ps = write_shader(out, pk, stages[2 * SKY_PASS + 1], 'pixel', jobs)
        for j in jobs:
            done, msg = compile_job(j)[1:]
            ok = ok and done
        # Material: +0x20 the shader object, +0x28 its data block (constant-buffer V#, then T#s, S#s,
        # then the parameter values), +0x30/+0x38 the texture list.
        data = pk.u64(material + 0x28)
        base, w1, count = struct.unpack_from('<III', pk.data, data)
        base |= (w1 & 0xFFF) << 32
        stride = (w1 >> 16) & 0x3FFF
        constants = struct.unpack_from(f'<{stride * count // 4}f', pk.data, base)
        textures = [pk.u64(pk.u64(material + 0x30) + 0x30 * i)
                    for i in range(pk.u32(material + 0x38))]
        # Shader object header: +0x2c material T# count, +0x30 S# count,
        # +0x34 constant dwords, +0x38 parameter dwords.
        obj = shader.offset + 0x10
        samplers = pk.u32(obj + 0x30)
        kinds = [pk.u32(obj + 0x44 + 4 * i) for i in range(pk.u32(obj + 0x40))]
        at = data + 0x20 + 0x20 * pk.u32(obj + 0x2c) + 0x10 * samplers
        params = struct.unpack_from(f'<{sum(PARAM_KIND_DWORDS[k] for k in kinds)}f', pk.data, at)
        # The material's S#s follow its T# slots (4 dwords each), in the order
        # of the shader's material sampler slots.
        smp_at = data + 0x20 + 0x20 * pk.u32(obj + 0x2c)
        sampler_words = struct.unpack_from(f'<{4 * samplers}I', pk.data, smp_at)
        lines = [f'vs {vs}', f'ps {ps}', 'textures ' + ' '.join(f'{t:016x}' for t in textures),
                 'samplers ' + ' '.join(f'{w:08x}' for w in sampler_words),
                 'material ' + ' '.join(f'{v:.9g}' for v in constants),
                 'kinds ' + ' '.join(str(k) for k in kinds), 'params ' + ' '.join(f'{v:.9g}' for v in params)]
        # The shader's parameter table (object +0xb0: {pointer, count}), 16-byte
        # entries {u64 name hash, u64 info}: info byte 0 = type (0..3 = float..
        # float4), byte 1 = buffer (1 = the engine block, 2 = the material
        # constants), bits 16..31 = dword offset, high dword = rows.
        # Samplers the shader declares (object +0xc0: {pointer, count}), 32-byte
        # entries {u64 name hash, u32 S# slot, u32 S# words[4], ...}.
        smp_table, smp_count = pk.u64(obj + 0xc0), pk.u64(obj + 0xc8)
        for i in range(smp_count if smp_count < 16 else 0):
            slot, *words = struct.unpack_from('<5I', pk.data, smp_table + 32 * i + 8)
            lines.append(f'sampler {slot} ' + ' '.join(f'{w:08x}' for w in words))
        table, entries = pk.u64(obj + 0xb0), pk.u64(obj + 0xb8)
        for i in range(entries if entries < 64 else 0):
            h, info = struct.unpack_from('<QQ', pk.data, table + 16 * i)
            lines.append(f'param {h:016x} {(info >> 8) & 0xFF} {(info >> 16) & 0xFFFF} {info >> 32} {info & 0xFF}')
        with open(os.path.join(out, 'packs', f'sky_{weather}.sky'), 'w') as f:
            f.write('\n'.join(lines) + '\n')
        print(f'sky {weather}: vs {vs} ps {ps}, {len(textures)} textures, {len(constants)} constants, kinds {kinds}')
    return ok


def main(argv):
    args = [a for a in argv[1:]]
    if '--lighting' in args:
        # The engine's own full-screen passes: lighting, exposure metering, tone map.
        args.remove('--lighting')
        out = default_out()
        os.makedirs(os.path.join(out, 'shaders'), exist_ok=True)
        ok = build_lighting(out, args[0])
        ok = build_compute(out, args[0], LUMINANCE_ID, 'luminance') and ok
        ok = build_tonemap(out, args[0]) and ok
        os.makedirs(os.path.join(out, 'packs'), exist_ok=True)
        ok = build_sky(out, args[0]) and ok
        ok = build_post(out, args[0]) and ok
        return 0 if ok else 1
    out = default_out()
    jobs_n = os.cpu_count() or 4
    if '--out' in args:
        i = args.index('--out')
        out = args[i + 1]
        del args[i:i + 2]
    if '--jobs' in args:
        i = args.index('--jobs')
        jobs_n = int(args[i + 1])
        del args[i:i + 2]
    if len(args) < 2:
        print(__doc__)
        return 2
    cache, packs = args[0], args[1:]
    os.makedirs(os.path.join(out, 'shaders'), exist_ok=True)
    os.makedirs(os.path.join(out, 'packs'), exist_ok=True)
    lib = mt.Library(cache)
    jobs = []
    for name in packs:
        pk = xp.load(os.path.join(cache, name))
        imports = mt.xlnk_imports(pk)
        lines, ok = [], 0
        mats = sorted({pk.u64(r.off + 0x10) for r in xm.find_records(pk)})
        for m in mats:
            ref = mt.material_shader(pk, m, imports, lib)
            stages = mt.object_stages(ref) if ref else []
            if len(stages) < 2:
                continue
            vs = write_shader(out, ref.pack, stages[0], 'vertex', jobs)
            ps = write_shader(out, ref.pack, stages[1], 'pixel', jobs)
            if vs and ps:
                line = f'{m:x} {vs} {ps}'
                k = pass_of_type(ref, SHADOW_PASS_TYPE)
                if k is not None and 2 * k + 1 < len(stages):
                    svs = write_shader(out, ref.pack, stages[2 * k], 'vertex', jobs)
                    sps = write_shader(out, ref.pack, stages[2 * k + 1], 'pixel', jobs)
                    if svs and sps:
                        line += f' {svs} {sps}'
                lines.append(line)
                ok += 1
        with open(os.path.join(out, 'packs', os.path.splitext(name)[0] + '.materials'), 'w') as f:
            f.write('\n'.join(lines) + '\n')
        print(f'{name}: {ok}/{len(mats)} materials have translated main-pass shaders')
    jobs = sorted(set(jobs))
    todo = [j for j in jobs if not os.path.exists(j[1])]
    print(f'compiling {len(todo)} of {len(jobs)} shaders with {jobs_n} workers...')
    failed = 0
    with concurrent.futures.ProcessPoolExecutor(jobs_n) as pool:
        for path, good, msg in pool.map(compile_job, todo):
            if not good:
                failed += 1
                print('  failed', os.path.basename(path), msg.splitlines()[0] if msg else '')
    print(f'done: {len(jobs) - failed} compiled, {failed} failed; cache at {out}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

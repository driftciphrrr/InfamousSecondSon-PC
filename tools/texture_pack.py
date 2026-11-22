#!/usr/bin/env python3
"""Makes a texture pack from dumped textures: each picture larger (2x / 4x a side, for quality)
or smaller (1/2, 1/4, 1/8 a side, for speed and video memory), for TextureReplacer to load.

    python tools/texture_pack.py [--scale 2] [--in <dump folder>] [--out <replace folder>]

The dump folder is textures\\dump\\ (settings.ini [Advanced] dump_textures = true, or
INFAMOUS_DUMP_TEXTURES=1), the output textures\\replace\\, both under
%LOCALAPPDATA%\\InfamousSecondSon\\Engine by default. Each file keeps its dump name, <hash>_<W>x<H>_<format>.dds: W x H is the game's size,
which tells the emulator what the picture replaces when its own size differs.

Only block-compressed textures (BC1-BC7) are packed; the emulator takes pictures of another size
only for those.

Larger: the new top levels are made from the first level (the dump's .png of it), the game's own
levels follow unchanged, so the picture looks as before wherever the game draws it at its own
size or smaller, and sharper close up. How each texture is enlarged depends on what it holds:
  - colour art (sRGB formats): Real-ESRGAN if installed (realesrgan-ncnn-vulkan on PATH, in
    tools\\bin\\, or --esrgan <exe>), else a Lanczos resize, which the tool says it fell back to;
  - normal maps (BC5): Lanczos, then the vectors made unit length again;
  - everything else (linear BC1 / BC3 / BC7, BC4: masks, roughness, packed data): Lanczos.
    An AI upscaler invents detail, which in data maps is wrong values, not detail. --ai-all
    sends them to Real-ESRGAN anyway.
The new levels are compressed by texconv (DirectXTex) if it is on PATH or in tools\\bin\\, else
by the tool's own encoders (BC1, BC3, BC4, BC5, BC7 mode 6; slower and somewhat lower quality).
BC2 and BC6H need texconv.

Smaller: the dump's top levels are left out, nothing is compressed again (no loss beyond the
smaller size). Needs the dump to have those levels.
"""

from __future__ import annotations

import argparse
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor
from dataclasses import dataclass
from pathlib import Path

try:
    from PIL import Image
except ImportError:  # pragma: no cover
    Image = None

DDS_MAGIC = 0x20534444
DX10 = 0x30315844
HEADER_BYTES = 148

# DXGI format -> (name, bytes a 4x4 block, kind, texconv name)
FORMATS = {
    71: ("BC1", 8, "data", "BC1_UNORM"),
    72: ("BC1 sRGB", 8, "color", "BC1_UNORM_SRGB"),
    74: ("BC2", 16, "data", "BC2_UNORM"),
    75: ("BC2 sRGB", 16, "color", "BC2_UNORM_SRGB"),
    77: ("BC3", 16, "data", "BC3_UNORM"),
    78: ("BC3 sRGB", 16, "color", "BC3_UNORM_SRGB"),
    80: ("BC4", 8, "data", "BC4_UNORM"),
    81: ("BC4 snorm", 8, "skip", "BC4_SNORM"),
    83: ("BC5", 16, "normal", "BC5_UNORM"),
    84: ("BC5 snorm", 16, "skip", "BC5_SNORM"),
    95: ("BC6H", 16, "skip", "BC6H_UF16"),
    96: ("BC6H signed", 16, "skip", "BC6H_SF16"),
    98: ("BC7", 16, "data", "BC7_UNORM"),
    99: ("BC7 sRGB", 16, "color", "BC7_UNORM_SRGB"),
}
OWN_ENCODERS = {71, 72, 77, 78, 80, 83, 98, 99}


# ----------------------------------------------------------------------------------------------
# .dds files


@dataclass
class Dds:
    width: int
    height: int
    mips: int
    dxgi: int
    data: bytes


def read_dds(path: Path) -> Dds:
    raw = path.read_bytes()
    if len(raw) < HEADER_BYTES:
        raise ValueError("too short")
    h = struct.unpack_from("<37I", raw, 0)
    if h[0] != DDS_MAGIC or h[21] != DX10:
        raise ValueError("not a .dds with a DX10 header")
    return Dds(width=h[4], height=h[3], mips=max(h[7], 1), dxgi=h[32], data=raw[HEADER_BYTES:])


def mip_bytes(dxgi: int, width: int, height: int, mip: int) -> int:
    w = max(width >> mip, 1)
    h = max(height >> mip, 1)
    return ((w + 3) // 4) * ((h + 3) // 4) * FORMATS[dxgi][1]


def write_dds(path: Path, dxgi: int, width: int, height: int, mips: int, data: bytes) -> None:
    # The same header the emulator writes for dumps (TextureReplacer, WriteDds).
    header = [0] * 32
    header[0] = DDS_MAGIC
    header[1] = 124
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    header[3] = height
    header[4] = width
    header[5] = mip_bytes(dxgi, width, height, 0)
    header[7] = mips
    header[19] = 32
    header[20] = 0x4
    header[21] = DX10
    header[27] = 0x1000 | (0x8 | 0x400000 if mips > 1 else 0)
    dx10 = [dxgi, 3, 0, 1, 0]
    tmp = path.with_suffix(".tmp")
    tmp.write_bytes(struct.pack("<32I", *header) + struct.pack("<5I", *dx10) + data)
    os.replace(tmp, path)


def parse_name(path: Path) -> tuple[int, int] | None:
    """The game's size from a dump name, <hash>_<W>x<H>_<format>.dds."""
    parts = path.stem.split("_")
    if len(parts) < 3 or len(parts[0]) != 16:
        return None
    try:
        w, h = parts[1].split("x")
        return int(w), int(h)
    except ValueError:
        return None


# ----------------------------------------------------------------------------------------------
# Block compression (the tool's own encoders, used without texconv). Endpoints are the corners of
# the block's colour bounding box along its main diagonal, indices the nearest point on that line.


def _axis_endpoints(px: list[tuple[int, ...]], channels: int) -> tuple[list[int], list[int]]:
    lo = [min(p[c] for p in px) for c in range(channels)]
    hi = [max(p[c] for p in px) for c in range(channels)]
    ref = max(range(channels), key=lambda c: hi[c] - lo[c])
    mean = [sum(p[c] for p in px) / 16 for c in range(channels)]
    e0, e1 = list(lo), list(hi)
    for c in range(channels):
        if c == ref:
            continue
        cov = sum((p[ref] - mean[ref]) * (p[c] - mean[c]) for p in px)
        if cov < 0:
            e0[c], e1[c] = hi[c], lo[c]
    return e0, e1


def _project(px, e0, e1, channels: int, steps: int) -> list[int]:
    d = [e1[c] - e0[c] for c in range(channels)]
    dd = sum(v * v for v in d)
    if dd == 0:
        return [0] * 16
    out = []
    for p in px:
        t = sum((p[c] - e0[c]) * d[c] for c in range(channels)) / dd
        out.append(min(max(int(t * steps + 0.5), 0), steps))
    return out


def _to565(c) -> int:
    return (min(int(c[0]) * 31 + 127, 255 * 31) // 255) << 11 | \
           (min(int(c[1]) * 63 + 127, 255 * 63) // 255) << 5 | \
           (min(int(c[2]) * 31 + 127, 255 * 31) // 255)


def _from565(v: int) -> tuple[int, int, int]:
    return (v >> 11) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31


def encode_bc1_color(px, punch_alpha: bool) -> bytes:
    transparent = [punch_alpha and p[3] < 128 for p in px]
    solid = [p for p, t in zip(px, transparent) if not t] or px
    e0, e1 = _axis_endpoints(solid, 3)
    c0, c1 = _to565(e0), _to565(e1)
    three = any(transparent)
    if three:
        if c0 > c1:
            c0, c1 = c1, c0
        p0, p1 = _from565(c0), _from565(c1)
        pal = [p0, p1, tuple((a + b) // 2 for a, b in zip(p0, p1))]
        order = [0, 2, 1]
        idx = _project(px, p0, p1, 3, 2)
        bits = 0
        for i, (k, t) in enumerate(zip(idx, transparent)):
            bits |= (3 if t else order[k]) << (2 * i)
        return struct.pack("<HHI", c0, c1, bits)
    if c0 == c1:
        return struct.pack("<HHI", c0, c1, 0)
    if c0 < c1:
        c0, c1 = c1, c0
    p0, p1 = _from565(c0), _from565(c1)
    idx = _project(px, p0, p1, 3, 3)
    order = [0, 2, 3, 1]  # line position 0..3 -> BC1 index
    bits = 0
    for i, k in enumerate(idx):
        bits |= order[k] << (2 * i)
    return struct.pack("<HHI", c0, c1, bits)


def encode_bc4_channel(values: list[int]) -> bytes:
    a0, a1 = max(values), min(values)
    if a0 == a1:
        return bytes([a0, a1]) + bytes(6)
    order = [1, 7, 6, 5, 4, 3, 2, 0]  # line position from a1 (0) to a0 (7) -> index
    bits = 0
    for i, v in enumerate(values):
        k = min(max(int((v - a1) * 7 / (a0 - a1) + 0.5), 0), 7)
        bits |= order[k] << (3 * i)
    return bytes([a0, a1]) + bits.to_bytes(6, "little")


BC7_WEIGHTS = [0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64]


def _bc7_quantize(e: list[int]) -> tuple[list[int], int]:
    best = None
    for p in (0, 1):
        q = [min(max((v - p + 1) // 2, 0), 127) for v in e]
        err = sum(((c << 1 | p) - v) ** 2 for c, v in zip(q, e))
        if best is None or err < best[0]:
            best = (err, q, p)
    return best[1], best[2]


def encode_bc7_mode6(px) -> bytes:
    e0, e1 = _axis_endpoints(px, 4)
    q0, p0 = _bc7_quantize(e0)
    q1, p1 = _bc7_quantize(e1)
    r0 = [c << 1 | p0 for c in q0]
    r1 = [c << 1 | p1 for c in q1]
    t = _project(px, r0, r1, 4, 15)
    if t[0] >= 8:  # The first index's top bit is implied 0: swap the ends.
        q0, q1, p0, p1 = q1, q0, p1, p0
        t = [15 - k for k in t]
    bits = 1 << 6
    pos = 7
    for c in range(4):
        bits |= q0[c] << pos
        pos += 7
        bits |= q1[c] << pos
        pos += 7
    bits |= p0 << pos
    bits |= p1 << (pos + 1)
    pos += 2
    for i, k in enumerate(t):
        width = 3 if i == 0 else 4
        bits |= k << pos
        pos += width
    return bits.to_bytes(16, "little")


def encode_level(img, dxgi: int) -> bytes:
    """Compresses an RGBA picture with the tool's own encoders."""
    w, h = img.size
    raw = img.tobytes()
    out = bytearray()
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            px = []
            for y in range(by, by + 4):
                yy = min(y, h - 1)
                for x in range(bx, bx + 4):
                    o = (yy * w + min(x, w - 1)) * 4
                    px.append(tuple(raw[o:o + 4]))
            if dxgi in (71, 72):
                out += encode_bc1_color(px, punch_alpha=True)
            elif dxgi in (77, 78):
                out += encode_bc4_channel([p[3] for p in px]) + encode_bc1_color(px, False)
            elif dxgi == 80:
                out += encode_bc4_channel([p[0] for p in px])
            elif dxgi == 83:
                out += encode_bc4_channel([p[0] for p in px]) + encode_bc4_channel([p[1] for p in px])
            elif dxgi in (98, 99):
                out += encode_bc7_mode6(px)
            else:
                raise ValueError(f"no own encoder for DXGI {dxgi}")
    return bytes(out)


# ----------------------------------------------------------------------------------------------
# External programs


def find_program(names: list[str], explicit: str | None) -> str | None:
    if explicit:
        return explicit if Path(explicit).exists() else None
    here = Path(__file__).resolve().parent / "bin"
    for name in names:
        for candidate in (here / name, here / (name + ".exe")):
            if candidate.exists():
                return str(candidate)
        found = shutil.which(name)
        if found:
            return found
    return None


def texconv_encode(texconv: str, img, dxgi: int, work: Path) -> bytes:
    src = work / "level.png"
    img.save(src)
    fmt = FORMATS[dxgi][3]
    args = [texconv, "-nologo", "-y", "-m", "1", "-f", fmt, "-o", str(work), str(src)]
    if dxgi in (72, 75, 78, 99):
        args[1:1] = ["-srgb"]
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    out = (work / "level.dds").read_bytes()
    magic = struct.unpack_from("<I", out, 84)[0]
    offset = HEADER_BYTES if magic == DX10 else 128
    return out[offset:offset + mip_bytes(dxgi, img.size[0], img.size[1], 0)]


def esrgan_upscale(esrgan: str, img, factor: int, work: Path):
    """Real-ESRGAN at 4x (its general model), resized to the factor asked for."""
    src = work / "esrgan_in.png"
    dst = work / "esrgan_out.png"
    img.convert("RGB").save(src)
    model_dir = Path(esrgan).parent / "models"
    args = [esrgan, "-i", str(src), "-o", str(dst), "-s", "4", "-n", "realesrgan-x4plus"]
    if model_dir.exists():
        args += ["-m", str(model_dir)]
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    out = Image.open(dst).convert("RGB")
    size = (img.size[0] * factor, img.size[1] * factor)
    if out.size != size:
        out = out.resize(size, Image.LANCZOS)
    return out


# ----------------------------------------------------------------------------------------------
# Packing one texture


PAD = 8  # Pixels wrapped around the picture before enlarging it, so tiling edges stay seamless.


def wrap_pad(img, pad: int):
    w, h = img.size
    canvas = Image.new(img.mode, (w + 2 * pad, h + 2 * pad))
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            canvas.paste(img, (pad + dx * w, pad + dy * h))
    return canvas


def enlarge(img, factor: int, kind: str, esrgan: str | None, ai_all: bool, work: Path):
    """The picture factor times larger a side, and how it was made."""
    w, h = img.size
    pad = min(PAD, w, h)
    padded = wrap_pad(img, pad)
    size = (padded.size[0] * factor, padded.size[1] * factor)
    use_ai = esrgan is not None and (kind == "color" or (ai_all and kind == "data"))
    if use_ai:
        rgb = esrgan_upscale(esrgan, padded, factor, work)
        alpha = padded.getchannel("A").resize(size, Image.LANCZOS)
        big = rgb.convert("RGBA")
        big.putalpha(alpha)
        how = "Real-ESRGAN"
    else:
        big = padded.resize(size, Image.LANCZOS)
        how = "Lanczos"
    big = big.crop((pad * factor, pad * factor, (pad + w) * factor, (pad + h) * factor))
    if kind == "normal":
        big = renormalize(big)
        how += " + renormalize"
    return big, how


def renormalize(img):
    """Two-channel normal map (x, y in red, green): vectors resampled shorter or longer than one
    are made unit length again (as far as x, y go; the shader rebuilds z)."""
    raw = bytearray(img.tobytes())
    for o in range(0, len(raw), 4):
        x = raw[o] / 127.5 - 1.0
        y = raw[o + 1] / 127.5 - 1.0
        l2 = x * x + y * y
        if l2 > 1.0:
            s = 1.0 / math.sqrt(l2)
            raw[o] = min(max(int((x * s + 1.0) * 127.5 + 0.5), 0), 255)
            raw[o + 1] = min(max(int((y * s + 1.0) * 127.5 + 0.5), 0), 255)
    return Image.frombytes("RGBA", img.size, bytes(raw))


@dataclass
class Job:
    src: Path
    out: Path
    scale_shift: int
    esrgan: str | None
    texconv: str | None
    ai_all: bool
    max_size: int


def pack_one(job: Job) -> tuple[str, str]:
    """(status, message) for one dumped texture."""
    name = job.src.name
    guest = parse_name(job.src)
    if guest is None:
        return "skip", f"{name}: not a dump name (<hash>_<W>x<H>_<format>.dds)"
    try:
        dds = read_dds(job.src)
    except (OSError, ValueError) as error:
        return "skip", f"{name}: {error}"
    if dds.dxgi not in FORMATS:
        return "skip", f"{name}: not block-compressed (DXGI {dds.dxgi})"
    fmt_name, _, kind, _ = FORMATS[dds.dxgi]
    if (dds.width, dds.height) != guest:
        return "skip", f"{name}: the file is {dds.width}x{dds.height}, its name says {guest}"
    shift = job.scale_shift

    if shift < 0:
        drop = -shift
        if dds.mips <= drop or min(dds.width, dds.height) >> drop < 4:
            return "skip", f"{name}: too small or too few levels to make {1}/{1 << drop}x"
        offset = sum(mip_bytes(dds.dxgi, dds.width, dds.height, m) for m in range(drop))
        write_dds(job.out, dds.dxgi, dds.width >> drop, dds.height >> drop, dds.mips - drop,
                  dds.data[offset:])
        return "ok", f"{name}: {fmt_name} {dds.width}x{dds.height} -> " \
                     f"{dds.width >> drop}x{dds.height >> drop} (top {drop} levels left out)"

    factor = 1 << shift
    if max(dds.width, dds.height) * factor > job.max_size:
        return "skip", f"{name}: would be over {job.max_size} a side"
    if kind == "skip":
        return "skip", f"{name}: {fmt_name} (HDR or signed) isn't enlarged"
    if job.texconv is None and dds.dxgi not in OWN_ENCODERS:
        return "skip", f"{name}: {fmt_name} needs texconv"
    png = job.src.with_suffix(".png")
    if not png.exists():
        return "skip", f"{name}: no .png of its first level next to it (dumped by the emulator)"
    first = Image.open(png).convert("RGBA")
    if first.size != (dds.width, dds.height):
        return "skip", f"{name}: its .png is {first.size}, not {dds.width}x{dds.height}"

    with tempfile.TemporaryDirectory(prefix="texpack_") as tmp:
        work = Path(tmp)
        big, how = enlarge(first, factor, kind, job.esrgan, job.ai_all, work)
        levels = []
        for level in range(shift):
            size = (max(big.size[0] >> level, 1), max(big.size[1] >> level, 1))
            pic = big if level == 0 else big.resize(size, Image.LANCZOS)
            if job.texconv:
                levels.append(texconv_encode(job.texconv, pic, dds.dxgi, work))
            else:
                levels.append(encode_level(pic, dds.dxgi))
    # The game's own levels follow, as they are.
    tail = dds.data[:sum(mip_bytes(dds.dxgi, dds.width, dds.height, m) for m in range(dds.mips))]
    write_dds(job.out, dds.dxgi, big.size[0], big.size[1], dds.mips + shift,
              b"".join(levels) + tail)
    return "ok", f"{name}: {fmt_name} {dds.width}x{dds.height} -> {big.size[0]}x{big.size[1]} ({how})"


def main() -> int:
    # The emulator's folder (common/path_util.cpp): %LOCALAPPDATA%\InfamousSecondSon\Engine.
    appdata = Path(os.environ.get("LOCALAPPDATA", ".")) / "InfamousSecondSon" / "Engine" / "textures"
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--in", dest="src", type=Path, default=appdata / "dump",
                        help="folder of dumped .dds (and .png) files")
    parser.add_argument("--out", type=Path, default=appdata / "replace",
                        help="where the emulator loads replacements from")
    parser.add_argument("--scale", default="2",
                        help="2 or 4 (larger), 1/2, 1/4 or 1/8 (smaller); default 2")
    parser.add_argument("--esrgan", help="path of realesrgan-ncnn-vulkan(.exe)")
    parser.add_argument("--texconv", help="path of texconv(.exe)")
    parser.add_argument("--no-ai", action="store_true", help="Lanczos only")
    parser.add_argument("--ai-all", action="store_true",
                        help="Real-ESRGAN for linear (data) textures too, not only colour art")
    parser.add_argument("--max-size", type=int, default=8192, help="largest side made")
    parser.add_argument("--min-size", type=int, default=64,
                        help="smallest side of the game's texture to pack")
    parser.add_argument("--force", action="store_true", help="write over files already there")
    parser.add_argument("--jobs", type=int, default=max((os.cpu_count() or 2) - 1, 1))
    parser.add_argument("--only", nargs="*", default=[], help="hashes (16 hex digits) to pack")
    args = parser.parse_args()
    if Image is None:
        print("Pillow is needed: python -m pip install pillow")
        return 1

    scales = {"2": 1, "4": 2, "1/2": -1, "0.5": -1, "1/4": -2, "0.25": -2, "1/8": -3,
              "0.125": -3}
    if args.scale not in scales:
        print(f"--scale {args.scale}: use one of 2, 4, 1/2, 1/4, 1/8")
        return 1
    shift = scales[args.scale]

    esrgan = None
    texconv = find_program(["texconv"], args.texconv)
    if shift > 0:
        if not args.no_ai:
            esrgan = find_program(["realesrgan-ncnn-vulkan"], args.esrgan)
        if esrgan:
            print(f"Upscaler: Real-ESRGAN ({esrgan}) for colour art, Lanczos for the rest")
        else:
            print("Upscaler: no Real-ESRGAN found (realesrgan-ncnn-vulkan on PATH or in "
                  "tools\\bin\\): falling back to a Lanczos resize for every texture. That "
                  "makes them larger, not more detailed.")
        print(f"Encoder: {'texconv (' + texconv + ')' if texconv else "the tool's own (slow); put texconv on PATH for speed"}")

    files = sorted(args.src.glob("*.dds"))
    only = {h.lower() for h in args.only}
    jobs = []
    for src in files:
        guest = parse_name(src)
        if only and src.name[:16].lower() not in only:
            continue
        if guest and min(guest) < args.min_size:
            continue
        out = args.out / src.name
        if out.exists() and not args.force:
            continue
        jobs.append(Job(src, out, shift, esrgan, texconv, args.ai_all, args.max_size))
    if not jobs:
        print(f"Nothing to pack in {args.src} (or all of it is in {args.out} already; --force)")
        return 0
    args.out.mkdir(parents=True, exist_ok=True)
    print(f"Packing {len(jobs)} textures from {args.src} to {args.out}, scale {args.scale}")

    done = skipped = 0
    # Real-ESRGAN uses the GPU itself: one at a time.
    workers = 1 if esrgan else args.jobs
    with ProcessPoolExecutor(max_workers=workers) as pool:
        for status, message in pool.map(pack_one, jobs):
            print(("  " if status == "ok" else "  skipped ") + message)
            done += status == "ok"
            skipped += status != "ok"
    print(f"{done} written, {skipped} skipped. The emulator loads them at its next start.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

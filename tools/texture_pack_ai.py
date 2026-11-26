#!/usr/bin/env python3
"""Makes an AI-upscaled pack of the game's colour art for texture_detail = epic.

    python tools/texture_pack_ai.py --esrgan <realesrgan-ncnn-vulkan.exe> [--out <replace folder>]

Reads textures\\dump, writes textures\\replace (under %LOCALAPPDATA%\\InfamousSecondSon\\Engine).
Only BC1 / BC3 colour art: texture_pack_data.txt lists the masks and packed maps to leave alone.
Textures of 512 and more become 2x a side, smaller ones 4x, up to --max-size (2048).

  1. Where the alpha cuts shapes out, the colour under transparent texels is junk (speckle, black):
     it is filled from the visible texels next to it, or an enlargement drags it into the edges.
  2. Real-ESRGAN (x4plus), on the picture wrapped around so tiling edges stay seamless.
  3. The AI shifts tints and wipes grain: the result is pulled back until, made smaller again, it
     has the game's colours (wholly from 4 texels up, --grain of it below).
  4. ISPC BC1 / BC3 for the new levels; the game's own levels follow unchanged.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE / "vendor" / "ispc_texcomp"))

import ispc_texcomp  # noqa: E402
from PIL import Image, ImageChops, ImageFilter  # noqa: E402

import texture_pack as tp  # noqa: E402

PAD = 16


def open_source(src: Path) -> Image.Image:
    return Image.open(src.with_suffix(".png")).convert("RGBA")


def cutout(img: Image.Image) -> bool:
    """Whether alpha hides texels whose colour is junk: black, or speckled, where alpha is ~0."""
    alpha = img.getchannel("A")
    low = alpha.point(lambda v: 255 if v < 16 else 0)
    share = low.histogram()[255] / (img.width * img.height)
    if share < 0.02:
        return False
    grey = img.convert("RGB").convert("L")
    if sum(i * n for i, n in enumerate(grey.histogram(low))) / max(low.histogram()[255], 1) < 6:
        return True
    speckle = ImageChops.difference(grey, grey.filter(ImageFilter.MedianFilter(3)))
    dots = speckle.point(lambda v: 255 if v > 60 else 0)
    return dots.histogram(low)[255] > 0.4 * dots.histogram()[255] > 0.4 * 3e-4 * alpha.width * alpha.height


def fill_hidden(img: Image.Image) -> Image.Image:
    """Colour under transparent texels replaced by that of the visible texels around them."""
    alpha = img.getchannel("A")
    rgb = img.convert("RGB")
    seen = alpha.point(lambda v: min(v * 4, 255))
    solid = Image.composite(rgb, Image.new("RGB", img.size), seen)
    result = rgb
    # Widest first, so that nearer colours go over farther ones.
    for radius in (64, 32, 16, 8, 4, 2, 1):
        if radius * 2 > min(img.size):
            continue
        blurred = solid.filter(ImageFilter.GaussianBlur(radius))
        weight = seen.filter(ImageFilter.GaussianBlur(radius))
        # blurred / weight, where enough of it is there to be divided.
        cells = list(zip(blurred.tobytes()[0::3], blurred.tobytes()[1::3], blurred.tobytes()[2::3],
                         weight.tobytes()))
        out = bytearray()
        mask = bytearray()
        for r, g, b, w in cells:
            if w >= 8:
                out += bytes((min(r * 255 // w, 255), min(g * 255 // w, 255),
                              min(b * 255 // w, 255)))
                mask.append(255)
            else:
                out += b"\0\0\0"
                mask.append(0)
        result = Image.composite(Image.frombytes("RGB", img.size, bytes(out)), result,
                                 Image.frombytes("L", img.size, bytes(mask)))
    return Image.composite(rgb, result, seen)


def premultiplied(img: Image.Image) -> bool:
    """Whether no colour is brighter than its alpha: drawn added to what is behind it, so colour
    put under transparent texels would show."""
    r, g, b, alpha = img.split()
    over = ImageChops.subtract(ImageChops.lighter(ImageChops.lighter(r, g), b), alpha)
    return sum(over.histogram()[17:]) < 0.005 * img.width * img.height


def fill_edges(img: Image.Image) -> Image.Image:
    """Colour under transparent texels replaced within 3 texels of visible ones, which a resize
    and filtering reach; farther in it stays the game's, as alpha may mean something else."""
    if premultiplied(img):
        return img.convert("RGB")
    near = img.getchannel("A").point(lambda v: 255 if v >= 16 else 0).filter(ImageFilter.MaxFilter(7))
    return Image.composite(fill_hidden(img), img.convert("RGB"), near)


def pull_back(big: Image.Image, small: Image.Image, weight: float) -> Image.Image:
    """The picture with the share `weight` of its difference from the smaller one taken out."""
    diff = ImageChops.subtract(small, big.resize(small.size, Image.BOX), 1, 128)
    if weight < 1:
        diff = Image.blend(Image.new(diff.mode, diff.size, (128,) * len(diff.getbands())), diff,
                           weight) if len(diff.getbands()) > 1 else \
            Image.blend(Image.new("L", diff.size, 128), diff, weight)
    return ImageChops.add(big, diff.resize(big.size, Image.BICUBIC), 1, -128)


def prepare(job) -> None:
    src, work = job
    img = open_source(src)
    cut = cutout(img)
    rgb = fill_edges(img) if cut else img.convert("RGB")
    pad = min(PAD, *img.size)
    tp.wrap_pad(rgb, pad).save(work / "in" / f"{src.stem}.rgb.png")
    lo, hi = img.getchannel("A").getextrema()
    if cut and lo != hi:
        tp.wrap_pad(img.getchannel("A"), pad).convert("RGB").save(
            work / "in" / f"{src.stem}.a.png")


def finish(job) -> str:
    src, out, work, factor, grain = job
    dds = tp.read_dds(src)
    img = open_source(src)
    pad = min(PAD, *img.size)
    size = (img.width * factor, img.height * factor)
    box = (pad * factor, pad * factor, pad * factor + size[0], pad * factor + size[1])
    padded = (img.width + 2 * pad, img.height + 2 * pad)
    big_size = (padded[0] * factor, padded[1] * factor)

    def load(kind: str, mode: str) -> tuple[Image.Image, Image.Image]:
        ai = Image.open(work / "out" / f"{src.stem}.{kind}.png").convert(mode)
        return (ai if ai.size == big_size else ai.resize(big_size, Image.LANCZOS),
                Image.open(work / "in" / f"{src.stem}.{kind}.png").convert(mode))

    rgb, game = load("rgb", "RGB")
    coarse = game.resize((padded[0] // 4, padded[1] // 4), Image.BOX)
    rgb = pull_back(rgb, game, grain)
    rgb = pull_back(rgb, coarse, 1.0).crop(box)
    if (work / "out" / f"{src.stem}.a.png").exists():
        alpha, game_alpha = load("a", "L")
        alpha = pull_back(alpha, game_alpha, 0.8).crop(box)
    else:
        a = img.getchannel("A")
        lo, hi = a.getextrema()
        alpha = Image.new("L", size, lo) if lo == hi else \
            tp.wrap_pad(a, pad).resize(big_size, Image.LANCZOS).crop(box)
    big = rgb.convert("RGBA")
    big.putalpha(alpha)

    levels = []
    for level in range(factor.bit_length() - 1):
        dim = (size[0] >> level, size[1] >> level)
        pic = big if level == 0 else big.resize(dim, Image.LANCZOS)
        if dds.dxgi in (71, 72):
            # ISPC's BC1 has no transparent texels: the few pictures with any use the tool's own.
            if alpha.getextrema()[0] < 128:
                levels.append(tp.encode_level(pic, dds.dxgi))
                continue
            encode = ispc_texcomp.compress_blocks_bc1
        else:
            encode = ispc_texcomp.compress_blocks_bc3
        # The binding's BC1 buffer is twice the size it should be, the rest of it unset.
        blocks = bytes(encode(ispc_texcomp.RGBASurface(pic.tobytes(), *dim, dim[0] * 4)))
        levels.append(blocks[:tp.mip_bytes(dds.dxgi, *dim, 0)])
    tail = dds.data[:sum(tp.mip_bytes(dds.dxgi, dds.width, dds.height, m)
                         for m in range(dds.mips))]
    tp.write_dds(out, dds.dxgi, *size, dds.mips + len(levels), b"".join(levels) + tail)
    return f"{src.name}: {img.width}x{img.height} -> {size[0]}x{size[1]}"


def main() -> int:
    base = Path(os.environ["LOCALAPPDATA"]) / "InfamousSecondSon" / "Engine" / "textures"
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--in", dest="src", type=Path, default=base / "dump")
    parser.add_argument("--out", type=Path, default=base / "replace")
    parser.add_argument("--esrgan", required=True, type=Path)
    parser.add_argument("--max-size", type=int, default=2048)
    parser.add_argument("--grain", type=float, default=0.6)
    parser.add_argument("--only", nargs="*", default=[])
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    leave = {line.strip() for line in (HERE / "texture_pack_data.txt").read_text().splitlines()
             if line and line[0] != "#"}
    # Never a button prompt: those have key pictures of their own.
    for folder in (args.out, HERE.parent / "app" / "resources" / "tex_replace" / "dds",
                   HERE.parent / "app" / "resources" / "tex_replace" / "dds" / "xbox"):
        for path in folder.glob("*.dds"):
            if "_kbm" in path.name or "_q." in path.name or "_xbox" in path.name:
                leave.add(path.name[:16])

    jobs = []
    for src in sorted(args.src.glob("*.dds")):
        key = src.name[:16]
        out = args.out / src.name
        size = tp.parse_name(src)
        if size is None or key in leave or (args.only and key not in args.only):
            continue
        if min(size) < 64 or size[0] & (size[0] - 1) or size[1] & (size[1] - 1):
            continue
        if (out.exists() and not args.force) or not src.with_suffix(".png").exists():
            continue
        dds = tp.read_dds(src)
        if dds.dxgi not in (71, 72, 77, 78) or (dds.width, dds.height) != size:
            continue
        if dds.mips < 2:  # UI and video pictures, drawn at their own size.
            continue
        factor = 4 if max(size) <= 256 else 2
        if max(size) * factor > args.max_size:
            continue
        jobs.append((src, out, factor))
    print(f"{len(jobs)} textures")
    if not jobs:
        return 0
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="texpack_") as tmp:
        work = Path(tmp)
        (work / "in").mkdir()
        (work / "out").mkdir()
        with ProcessPoolExecutor() as pool:
            list(pool.map(prepare, [(src, work) for src, _, _ in jobs], chunksize=4))
            print("AI", flush=True)
            subprocess.run([str(args.esrgan), "-i", str(work / "in"), "-o", str(work / "out"),
                            "-n", "realesrgan-x4plus", "-s", "4", "-t", "256", "-m",
                            str(args.esrgan.parent / "models")],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            print("Encoding", flush=True)
            total = 0
            for line in pool.map(finish, [(s, o, work, f, args.grain) for s, o, f in jobs],
                                 chunksize=2):
                total += 1
        print(f"{total} written to {args.out}, "
              f"{sum(o.stat().st_size for _, o, _ in jobs) >> 20} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Makes the texture pack of every texture in the game's archives, for texture_detail = epic.

    tools\\xpps_dump_textures <game>\\art\\cache <dump> <dump>.csv
    python tools/texture_pack_all.py --dump <dump> --csv <dump>.csv --esrgan <exe> [--out <folder>]

The archives hold most textures twice: whole (streamed in up close) and without the first level.
  - Copies without it get the game's own whole texture: real detail, nothing made up.
  - Whole ones are enlarged by Real-ESRGAN, 2x a side from 512 up, 4x below, none over 2048:
    colour as tools/texture_pack_ai.py does, normal maps (BC5) and gloss / specular / height
    (BC4) as well. Each is pulled back to the game's own values, normal maps wholly.
  - Left alone: distant stand-ins (imposter*), texture_pack_data.txt, pictures of one level (UI).
Files already in the output folder are kept, so a stopped run goes on where it was.
"""
from __future__ import annotations

import argparse, csv, hashlib, io, os, shutil, struct, subprocess, sys, time
from collections import defaultdict
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import texture_pack_ai as ai
import texture_pack as tp
import ispc_texcomp
from PIL import Image, ImageChops, ImageStat

Z = [[int(max(0.0, 1 - (a / 127.5 - 1) ** 2 - (b / 127.5 - 1) ** 2) ** 0.5 * 127.5 + 127.5)
      for b in range(256)] for a in range(256)]


def open_dds(path: Path) -> Image.Image:
    data = bytearray(path.read_bytes())
    if data[128] in (72, 78):  # PIL knows the Unorm ones; the stored values are the same.
        data[128] -= 1
    return Image.open(io.BytesIO(bytes(data)))


def open_source(src: Path) -> Image.Image:
    return open_dds(src).convert("RGBA")


ai.open_source = open_source


def kind(name: str) -> str:
    return "normal" if "_Bc5" in name else "data" if "_Bc4" in name else "colour"


def prepare(job) -> None:
    src, work = job
    k = kind(src.name)
    if k == "colour":
        ai.prepare(job)
        return
    img = open_dds(src)
    if k == "data":
        img = img.convert("L").convert("RGB")
    else:
        r, g = img.convert("RGB").split()[:2]
        z = bytes(Z[a][b] for a, b in zip(r.tobytes(), g.tobytes()))
        img = Image.merge("RGB", (r, g, Image.frombytes("L", r.size, z)))
    tp.wrap_pad(img, min(ai.PAD, *img.size)).save(work / "in" / f"{src.stem}.rgb.png",
                                                  compress_level=1)


MAX_DRIFT = 5.5  # Above it Real-ESRGAN made up lines (weaves, grids): enlarged plainly instead.


def drift(src: Path, out: Path) -> float:
    """How far the picture made smaller again is from the game's, where it is opaque."""
    small, big = open_source(src), open_source(out)
    solid = small.getchannel("A").point(lambda v: 255 if v >= 200 else 0)
    if not solid.getbbox():
        return 0.0
    diff = ImageChops.difference(big.convert("RGB").resize(small.size, Image.BOX), small.convert("RGB"))
    return max(ImageStat.Stat(diff, solid).mean)


def plain(src: Path, work: Path) -> None:
    """Puts a plain enlargement in the AI's place."""
    img = Image.open(work / "in" / f"{src.stem}.rgb.png").convert("RGB")
    img.resize((img.width * 4, img.height * 4), Image.LANCZOS).save(
        work / "out" / f"{src.stem}.rgb.png", compress_level=1)


def finish(job, again=False) -> str:
    src, out, work, factor, grain = job
    k = kind(src.name)
    if k == "colour":
        ai.finish((src, out.with_suffix(".part"), work, factor, grain))
        if drift(src, out.with_suffix(".part")) > MAX_DRIFT:
            plain(src, work)
            ai.finish((src, out.with_suffix(".part"), work, factor, grain))
        os.replace(out.with_suffix(".part"), out)
        return out.name
    dds = tp.read_dds(src)
    pad = min(ai.PAD, dds.width, dds.height)
    size = (dds.width * factor, dds.height * factor)
    box = (pad * factor, pad * factor, pad * factor + size[0], pad * factor + size[1])
    game = Image.open(work / "in" / f"{src.stem}.rgb.png").convert("RGB")
    big = Image.open(work / "out" / f"{src.stem}.rgb.png").convert("RGB")
    big_size = (game.width * factor, game.height * factor)
    if big.size != big_size:
        big = big.resize(big_size, Image.LANCZOS)
    if k == "data":
        game, big = game.convert("L"), big.convert("L")
    coarse = game.resize((game.width // 4, game.height // 4), Image.BOX)
    big = ai.pull_back(big, game, 1.0 if k == "normal" else 0.8)
    big = ai.pull_back(big, coarse, 1.0).crop(box)
    levels = []
    for level in range(factor.bit_length() - 1):
        dim = (size[0] >> level, size[1] >> level)
        pic = big if level == 0 else big.resize(dim, Image.BOX)
        # ISPC's BC4 takes one byte a texel and its BC5 two.
        if k == "data":
            raw, encode, stride = pic.tobytes(), ispc_texcomp.compress_blocks_bc4, 1
        else:
            raw, encode, stride = bytearray(dim[0] * dim[1] * 2), ispc_texcomp.compress_blocks_bc5, 2
            r, g = pic.split()[:2]
            raw[0::2], raw[1::2] = r.tobytes(), g.tobytes()
        blocks = bytes(encode(ispc_texcomp.RGBASurface(bytes(raw), *dim, dim[0] * stride)))
        levels.append(blocks[:tp.mip_bytes(dds.dxgi, *dim, 0)])
    tail = dds.data[:sum(tp.mip_bytes(dds.dxgi, dds.width, dds.height, m) for m in range(dds.mips))]
    part = out.with_suffix(".part")
    tp.write_dds(part, dds.dxgi, *size, dds.mips + len(levels), b"".join(levels) + tail)
    if not again and drift(src, part) > MAX_DRIFT:
        plain(src, work)
        return finish(job, True)
    os.replace(part, out)
    return out.name


def level_hashes(path: Path):
    dds = tp.read_dds(path)
    at, out = 0, []
    for m in range(dds.mips):
        n = tp.mip_bytes(dds.dxgi, dds.width, dds.height, m)
        out.append((max(dds.width >> m, 1), max(dds.height >> m, 1),
                    hashlib.blake2b(dds.data[at:at + n], digest_size=8).digest()))
        at += n
    return path.name, out


def main() -> int:
    base = Path(os.environ["LOCALAPPDATA"]) / "InfamousSecondSon" / "Engine" / "textures"
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--dump", type=Path, required=True)
    p.add_argument("--csv", type=Path, required=True)
    p.add_argument("--esrgan", type=Path, required=True)
    p.add_argument("--out", type=Path, default=base / "replace")
    p.add_argument("--work", type=Path, default=None)
    p.add_argument("--max-size", type=int, default=2048)
    p.add_argument("--grain", type=float, default=0.6)
    p.add_argument("--batch", type=int, default=240)
    p.add_argument("--only", nargs="*", default=[])
    args = p.parse_args()
    here = Path(__file__).resolve().parent
    leave = {l.strip() for l in (here / "texture_pack_data.txt").read_text().splitlines()
             if l and l[0] != "#"}
    prompts = here.parent / "app" / "resources" / "tex_replace" / "dds"
    for folder in (args.out, prompts, prompts / "xbox"):
        leave |= {f.name[:16] for f in folder.glob("*.dds")
                  if "_kbm" in f.name or "_q." in f.name or "_xbox" in f.name}
    rows = [r for r in csv.DictReader(open(args.csv))
            if not r["archive"].startswith(("imposter", "spec-world"))]
    groups = defaultdict(list)
    for r in rows:
        groups[r["name_hi"], r["name_lo"], r["file"].rsplit("_", 1)[1]].append(r["file"])
    args.out.mkdir(parents=True, exist_ok=True)
    with ProcessPoolExecutor() as pool:
        hashes = dict(pool.map(level_hashes, [args.dump / r["file"] for r in rows], chunksize=32))
        parent, originals = {}, []
        for files in groups.values():
            seen = {}
            for f in sorted(files, key=lambda f: -hashes[f][0][0] * hashes[f][0][1]):
                if hashes[f][0] in seen:
                    parent[f] = seen[hashes[f][0]]
                    continue
                originals.append(f)
                for m, level in enumerate(hashes[f]):
                    if m:
                        seen.setdefault(level, (f, m))
        copied = 0
        for f, (whole, m) in parent.items():
            if m <= 2 and max(hashes[f][0][:2]) >= 32 and f[:16] not in leave and \
                    not (args.out / f).exists() and (not args.only or f[:16] in args.only):
                shutil.copyfile(args.dump / whole, args.out / f)
                copied += 1
        jobs = []
        for f in originals:
            (w, h, _), out = hashes[f][0], args.out / f
            if f[:16] in leave or len(hashes[f]) < 2 or out.exists() or \
                    (args.only and f[:16] not in args.only):
                continue
            factor = 4 if max(w, h) <= 256 else 2
            if min(w, h) < 32 or max(w, h) < 64 or w & (w - 1) or h & (h - 1) or \
                    max(w, h) * factor > args.max_size:
                continue
            jobs.append((args.dump / f, out, factor))
        # Colour first, then relief, then the rest; the largest first in each.
        order = {"colour": 0, "normal": 1, "data": 2}
        jobs.sort(key=lambda j: (order[kind(j[0].name)], -j[0].stat().st_size))
        print(f"{copied} given the whole texture; {len(jobs)} to enlarge of {len(originals)}", flush=True)
        work_root = args.work or args.out.parent / "pack-work"
        start, failed = time.time(), []
        for i in range(0, len(jobs), args.batch):
            part = jobs[i:i + args.batch]
            work = work_root / str(i)
            shutil.rmtree(work, ignore_errors=True)
            (work / "in").mkdir(parents=True)
            (work / "out").mkdir()
            list(pool.map(prepare, [(s, work) for s, _, _ in part], chunksize=2))
            subprocess.run([str(args.esrgan), "-i", str(work / "in"), "-o", str(work / "out"),
                            "-n", "realesrgan-x4plus", "-s", "4", "-t", "256", "-j", "4:2:8", "-m",
                            str(args.esrgan.parent / "models")],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            futures = [(j, pool.submit(finish, (*j[:2], work, j[2], args.grain))) for j in part]
            for j, fut in futures:
                try:
                    fut.result()
                except Exception as error:
                    failed.append(f"{j[0].name}: {error!r}")
            shutil.rmtree(work, ignore_errors=True)
            print(f"{i + len(part)}/{len(jobs)} {time.time() - start:.0f}s failed {len(failed)}", flush=True)
        for line in failed:
            print(line)
        print("done", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

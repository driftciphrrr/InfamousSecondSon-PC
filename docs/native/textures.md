# Epic textures (texture_detail = epic)

`src/render/vulkan/epic_textures.cpp` rewrites the SPIR-V of the translated pixel shaders that fill
the G-buffer (5 or more outputs), from `PipelineCache::GetGameShader`, so cached translations and
the cache key stay as they are. Each plain 2D sample (`OpImageSampleImplicitLod`, no operands):

- takes a LOD bias of log2(render / output) while DLSS upscales (read at start, not live);
- is sharpened by its own contrast (sample minus a blurrier mip) from about its own size up;
- (value noise when magnified was taken out on 2026-11-24: it looked like dirt.)

`INFAMOUS_EPIC_DETAIL=0` turns it off. A change of texture detail while playing reaches these
shaders at the next start. Cost: 141 -> 133 fps standing on the beach (2026-11-24, single runs).

## The dots (fixed 2026-11-24)

DLSS was told Halton jitter the picture wasn't drawn with: the vertex shader code that applied it was
off since 10-25, so the scene only had the game's two positions (a lattice of dots, sharpening made
it stronger). Now `src/core/dlss_jitter.cpp`:

- The game picks its T2x window offset at eboot 0x472994 (parity at 0xe86ed0, +-0.5 / size in clip
  space). A cave there uses Halton positions, so every matrix follows. The weights draw's fourth
  subsample index (0x472252, constant buffer dword 15) carries the position's number, which the
  resolve reads, so DLSS and FSR 3 are told what was drawn.
- Moving the viewport (or the shader's position) instead doesn't work: meshes that read screen
  textures at their projected position come out moved twice (asked for 1 px, the picture moved 2).
- DLSS gets the picture before SMAA (the blend's third texture): SMAA shifts edges for the game's own
  two positions. `INFAMOUS_DLSS_PRE_AA=0` = after it.
- `dlss_composite.comp` has RCAS's noise limit.

Measured from saved inputs (`INFAMOUS_DLSS_DUMP` = a folder, script `dlss dump 40`), told against
seen shift, vertical r2 0.98 to 0.999 in five regions, horizontal 0.91 to 0.999; the game's own
phases come out as (-,-) and (+,+), and its motion vectors hold no jitter.
`INFAMOUS_DLSS_JITTER=game` brings the two positions (and the dots) back. `burst` captures frames
before DLSS: use `fullshot`. `hold` blocks the script, `trigger l2 255` doesn't.

Don't test with `INFAMOUS_DLSS_LOD_BIAS=on` on a real cache: its cache key differs, and the
pipeline cache is dropped on the way in and out.

## Video memory

`VRAM images:` in the log lists the largest. Bridge (checkpoint 47), DLSS Quality: the probes
(256x256[2048] BC6H, 176 MB), lightmaps (1024 BC6H, 153 MB). Medium halves the lightmaps, Low also
the probes (reflections a step blurrier). Textures High 742 / Medium 548 / Low 319 MB, all used
2256 / 2064 / 1840 MB; Low at 67% without DLSS 1632 MB. Presets: Lowest has Low, Low Medium.

The 2x pack of 11-22 was Lanczos, no AI: moved to `textures/replace-lanczos-20261122`.

Epic no longer stretches the detail distance: x2 drew lamps shining through the fog, at 12,540
draws (58 fps against 102); every distance test (14 places) shares the one scale.

## The AI pack

`tools/texture_pack_ai.py --esrgan <realesrgan-ncnn-vulkan.exe>` turns the dump into
`textures/replace`: 2x a side from 512 up, 4x below, none over 2048. Loaded only with
texture_detail = epic at start (`INFAMOUS_TEXTURE_PACK=0 | 1` decides it either way).

- Most colour art is BC1 / BC3 Unorm, not sRGB. `texture_pack_data.txt` lists what isn't art, the
  effect sprites and the weaves Real-ESRGAN got wrong.
- Cutouts hold black or speckle under transparent texels (two decoders agree, it is the game's data):
  filled from next to it first, or a resize drags it into the edges, as the Lanczos pack did.
- Real-ESRGAN alone shifts tints and wipes grain: the result is pulled back to the game's colours.
- The vendored ISPC BC1 binding returns twice the bytes, only the first half of them blocks.
- Only textures seen in a dump are in it: dump more places (`INFAMOUS_DUMP_TEXTURES=1`) and run again,
  files already made are kept.

In play at 1080p DLSS Quality the pack looks the same as the game's art (bridge, tunnel): its extra
level is hardly sampled from the third-person camera. Same scene +135 MB, 126 fps either way.

## All textures, from the archives (11-24)

`tools/xpps_dump_textures.cpp` (build line at its top) dumps every BC texture of `art/cache/*.xpps`
without playing: archives are uncompressed, a record is a T# whose address is the offset from header
u32 +40, then two dwords of name hash. 12,804 unique in 40 s; of 1,798 dumped in play 1,766 come out
byte for byte (the rest are read as sRGB or not in these). The name hash only adds its last letter,
so name_lo tells the role against its family: d colour, n normal (BC5), g gloss, s specular, h height.

Most textures exist twice: whole (`*.hires`) and without the first level: 4,088, all exactly level 1.
`tools/texture_pack_all.py` gives those copies the game's whole texture, and enlarges the originals
with Real-ESRGAN, normal and gloss / specular / height maps too. Left out: imposters (1,472), one-level
pictures (UI), texture_pack_data.txt, 2048s. ISPC's BC4 takes 1 byte a texel, BC5 2.

The pack's files are read by a thread of their own (TextureReplacer::QueueScaled) and swapped in between
submissions, 24 MB a frame at most; used from 5 GB of video memory, up to 85% of the budget.
Medium halves everything from 1024 a side, Low also normal and mask maps of 512.

Checked after making it: each file's own levels are the game's, made smaller it must match the game
(MAX_DRIFT 5.5, else enlarged plainly: weaves and grids got made-up lines); 21 that still strayed are
in texture_pack_data.txt. Cutouts keep the game's hidden colour beyond 3 texels, premultiplied ones all
of it. Bridge, 1080p DLSS Quality: textures 443 MB without, 1122-1138 with, Medium 347, Low 177; worst
frame the same; fps within the runs' own spread (115-149 without, 108-148 with).

## Video memory, 11-24/25

A session of the user's showed why lower texture quality gave nothing back while playing (Epic to Low:
images 2345 -> 1124 MB, used 3602 -> 3483 MB):

- The pack was chosen at the start and went on loading at Low. It follows the setting now
  (`TextureReplacer::PackOn`); the change also remakes textures under 512, one-level ones and cubes.
- Freed textures left holes in 32 MB blocks that others kept. Block-compressed textures have VMA
  pools of their own (16 MB blocks; over 4 MB each on its own), two of them: a change goes on in the
  other (`UseNextTexturePool`), or the new textures settle in the holes. `VRAM texture pools:` in the log.
- The change waits until the setting has stayed 0.6 s (the menu steps through the levels).
- All 7952 generic compute pipelines took ~195 MB: only those used in earlier sessions are built at the
  start (`generic_compute_used.txt`), the others when first used, from the driver's cache
  (`INFAMOUS_GENERIC_COMPUTE_ALL=1` builds all).
- The 128 MB BDA page table is sparse, with memory for the parts used (`INFAMOUS_SPARSE_BDA=0`).

Bridge, 1080p DLSS Quality: Epic 2793 -> 2341 MB; to Low while playing 1572 MB. `VRAM at start` lines
tell the steps of the start (472 MB before the game's first image, 730 before). Test script command:
`texture <low|medium|high|epic>`.

# Reverse-engineering research notes

## KCAP container and mesh format decoded (2026-10-09, later session)

This supersedes the earlier row/triple hypotheses below; those offsets were
read with the wrong phase. Implemented in `tools/xpps_pack.py`,
`tools/xpps_mesh.py`, and natively in `runtime/xpps.cpp`.

**Container.** `KCAP` is "PACK" byte-reversed. `u32@0x28` is the data start
and `u32@0x2c` the data size; they always sum to the file size. `u32@0xa0`
is a pool count (pool records 0x28 bytes apart from `0xc8`: `u8 type, 0xff,
u16 index, u32 size, u32 offset`). Pool type `0x01` = CPU, `0x12` = GPU
(256-byte aligned), `0x03` = link data. `u32@0xb0` is the section count; the
section table (12 bytes each: `u32 size, u32 offset, u16 align, u16 type`)
ends 0x10 bytes before the data start. Sections tile the data contiguously,
except runtime-only sections (e.g. type 9 in world tiles), which share the
link section's offset and extend past the file end with no stored bytes.

**Links.** The type-2 section holds byte-reversed chunks `ILNK`, `XLNK`,
`CID `, `OTYP`, `SPLP`, `END `. `ILNK`: `u32 n`, then `n` pairs
`(u32 kind, u32 count)`, then each group's `u16` stream. Words `0xC000|p`
select page `p`; other words `w` give the site `((p << 15) | w) * 4`.
Verified on 1,583 files: every kind-0 site holds a u64 data offset inside
the data block (zero out-of-range pointers). Kind 2 = relocated GCN vertex
buffer descriptors (V#), kind 3 = raw GPU-data pointers (index buffers,
shader code), kind 4 = texture descriptors (T#) and other GPU pointers.

**Section types observed in `reggie_truck`.** `0x0B` = shader/material
objects (kind-3 pointers to GPU code plus hashed parameter tables), `0x10`
and `0x03` = 96-byte texture descriptors, `0x00` = Havok 2013.2 physics
data (`hk_2013.2`, `hkpConvexVerticesShape`) followed by draw records,
`0x12` = GPU data.

**Draw record** (located structurally: a kind-0 pointer at `+0x60` targets
a kind-2 V# array and `+0x58` is a kind-3 site):
`+0x18 u16 triangles`, `+0x20 f32[6] bbox min/max`, `+0x58 u64 index
buffer (u16)`, `+0x60 u64 V# array`, `+0x68 u32 index count (= 3 * tris)`,
`+0x70 u32 stream count`, then 16-byte V#s (`base | stride<<16 | count |
dst_sel/nfmt/dfmt`). Stream 0 is position, `16_16_16_16` SNORM, XYZ = raw /
32768 in a per-mesh-object normalized [-1, 1] space (the bbox is exactly the
raw range); W is a Â±1 tangent sign. Other streams: `2_10_10_10` SNORM
normal/tangent, `16_16` float UV, `8_8_8_8` colour; characters add
`16_16_16_16` SINT bone indices and `8_8_8_8` UNORM weights.
**Every one of 97,738 records found across 333 files has max index ==
vertex count - 1.** Records with only a position stream (e.g. an 8-vertex
box) look like occlusion/bounds proxies.

**Mesh objects.** A structure with `+0x58` pointer to an array of record
pointers and `+0x60` count groups records sharing one normalized space.
`reggie_truck` has four: body (38 records), two doors with mirrors (8
each), and a wheel (5). Augustine's skinned body records are not listed by
such objects. Visually confirmed: the truck body, door and wheel and
Augustine's T-pose (coat, hair, boots) render correctly.

**Dequantization (solved).** Draw record `+0x38` is a float3 offset and
`+0x44` a float scale: `local_cm = snorm/32768 * scale + offset`. Truck door:
scale 71.4, offset (-77.8, 2.2, 11.1) puts the door 8-146 cm behind its
hinge, ~12 cm thick, ~142 cm tall. Wheel: scale 101 gives a 46 cm radius,
matching the 46 cm axle height in the matrices.

**Instancing (solved).** Section 0 holds the model root node: the u64 at
data `+0x08` reappears in section 0 followed by u32 `0x0100ffff` (truck
`0xf0`, `c17_i` `0xe0`). At node `+0x78` are three (u64 ptr, u64 count)
pairs: 8-byte instances, 3x4 row-major float matrices (translation in
column 3, centimetres), and u64 draw-slot pointers to draw records.
Instance = `u16 flags, u16 matrix, u16 (slot << 2 | 1), u16 key`. Null slot
pointers are draws supplied by other packs (truck lights/hubs). Instances
with non-zero flags (truck wheels: 0x80/0x180/0x200/0x100 on identity-
translation matrices) are joint-driven and need the skeleton.
Verified: the truck assembles with doors flush in the body (doors at
(124.9, Â±96.5, 126.7)); `c17_i` assembles into a complete building (4,588
instances, 1.13 M tris); `a15` into terrain with pines, rocks, and a
shoreline (3,638 instances). Tiles are in local coordinates (each spans
roughly Â±64 m around its own origin), so a tile-to-world placement table is
still needed. A 2-triangle 155 m quad at 87 m height in `c17_i` is treated
as a proxy plane by the viewer (heuristic, toggle with P).

**Multiple link sections.** Large packs (e.g. `world_seaport`) have several
type-2 sections; each is its own chunk stream ending in `END`, and ILNK
site lists in later sections continue where the previous ones stopped
(no duplicates, no null targets). The parsers now read every type-2
section; before this fix `world_seaport` lost all relocations.

**Tile-to-world placement (2026-10-09, solved for the Seattle districts).**
No explicit placement table was found: tile names appear only in
`playgo.pgm`, and neither tile content hashes nor root IDs are referenced
from `world_seaport`. Placement was recovered geometrically instead.
`world_seaport.xpps` records are in world coordinates; rasterized top-down
they show both city islands, the street grid, and a distant-terrain ring.
`tools/register_tiles` (C++) rasterizes each assembled tile and the world
records into heightmaps and scores translations by height-residual RMS.
Findings:
- Free search lands confident tiles on **exact multiples of 100 m**: tiles
  sit on a 100 m grid (each spans about Â±64 m, overlapping neighbours by
  ~14 m).
- Tiles are numbered **row-major** per district letter (rows by ascending
  y, then ascending x, skipping empty cells), e.g. b24-b29 occupy
  x = -800..-300 m at y = -400 m.
- `tools/tile_candidates.py` keeps confident, non-isolated matches that obey
  the numbering order (longest increasing subsequence) as anchors;
  `tools/solve_tile_layout.py` places the rest by order-preserving
  assignment over candidate cells. Result: 146 of 248 b/c/d tiles placed
  (79 anchors, 67 solved), saved as `data/seaport_tile_layout.csv`.
  Unplaced tiles include interiors (`_i`) and special/off-grid tiles.
- Verified visually: 8 tiles around `b26` and 17 tiles around `c31` (17 M
  triangles of downtown with towers and the waterfront) join seamlessly.
  Some "solved" placements on district edges (e.g. b9, b17, b18, b36, b43,
  b50, b51, b52) are lower-confidence. The village (`a` tiles,
  `world_village`) has not been registered yet.

**Textures (2026-10-09, solved for colour maps).** Texture sections (types
0x10/0x03, 0x60 bytes) hold a GCN T# at +0x28 (base relocated by ILNK kind
4) and an 8-byte texture name hash at +0x48. Every texture in the sampled
packs uses tiling index 13 (`Thin1DThin`: 1D-tiled, thin micro tiles):
8x8-element micro tiles stored row-major, element order inside a tile
interleaving bits x0 y0 x1 y1 x2 y2 (elements are 4x4 blocks for BC
formats); mip levels follow consecutively, each padded to whole micro
tiles. Formats seen: BC1, BC3, BC4, BC5, BC6, RGBA8. Verified by decoding
the truck's grime map and its "SALMON BAY COUNTY SHERIFF" decal sheet.
Materials (draw record +0x10) hold: +0x18 name hash, +0x20 shader object,
+0x28 constants V#, +0x30 pointer to 0x30-byte texture bindings and +0x38
count. Binding = u64 texture name hash, a runtime-filled pointer, a
material back-pointer, and u32 slot at +0x18. Slot 1 = albedo (BC1/BC3),
3 = normal (BC5), 4 = single-channel mask (BC4), 0 = HDR (BC6). Textures
are shared across packs (tile, `<tile>.hires.xpps` family-13 packs,
others), so `tools/index_textures.py` indexes all 1,621 packs: 68,105
descriptors, 9,180 distinct hashes; all 652 hashes bound by `c31`
resolve. Game data is right-handed: the viewer maps resource (x, y, z) to
(x, z, y) so decals are not mirrored. Verified: textured truck and textured
streamed city (brick, roads, trees, D.U.P. tower banners).

**Characters and skeleton (2026-10-09).** `hero.xpps` (family 14) is
Delsin. All 41 instances carry flags: 0x80 = default outfit (beanie, vest,
hoodie, jeans, sneakers; 1.84 m in T-pose, feet at z = 0), 0x81 = an
alternate set (rabbit-eared mask). Skinned records add a 16_16_16_16 SINT
stream of four palette bone indices and the following 8_8_8_8 UNORM stream
of weights; only three weights are stored and the first bone's weight is
255 minus their sum (all-255 bytes = rigid). The rig is the type-0x15
section: u64 locals pointer + u32 joint count (413) at +0x10/+0x18; locals
are 48 bytes (quaternion xyzw, translation, scale); joint 1 (pelvis) is at
101 cm; joint name hashes follow. A skin object in section 0 points at the
rig (+0) and, at +0x60/+0x68, to a 653-entry global bind-pose palette (4x4
float, row-vector, translation in the last row) and the matching 3x4
inverse-bind palette; `0xb540` maps palette entries to rig joints. Bind
palette validated: skinned torso vertices lie a median 21 cm from their
bone (141 cm for wrong readings). The u16 list after the joint hashes is
not a plain parent array (unresolved). The runtime poses characters
procedurally: arm bones (same height as the T-pose arm line, beyond the
innermost shoulder bone) rotate 72 degrees about the shoulder and vertices
are linear-blend skinned. Verified: Delsin stands, arms down, textured, on
a plaza near `c31` in world mode.
Leg pivots from the palette: the left leg line sits at y = 12.1 cm (hip
z = 94.1, knee z = 50.6, ankle z = 9.7) and the toes point to +X, so the
model faces +X in bind pose (the right side mirrors at -Y). The playable
character (runtime `CharacterModel`) swings thighs about the hips, flexes
shins about the knees, and swings arms about the shoulders, re-skinning
about 67k vertices per frame on the CPU.

**Gap filling.** `tools/fill_tile_gaps.py` scores every unplaced tile
against empty cells bordering the placed area (register_tiles candidates
mode) and accepts a tile's best cell when it is clearly better than its
next best and either the residual is under 6 m or the cell agrees with the
row-major numbering (tall tiles such as the D.U.P. structure in `c36` match
the low-detail world mesh with large residuals). Added c36 at (2, 0) next
to c31, plus b71 and b81; 149 seaport tiles placed.

**Open.** (1) Village tile placement; off-grid tiles (interiors, specials);
joint-driven placement via skeletons. (2) Texture decode from the T# descriptors
(likely GCN tiled layouts). (3) Shader/material binding. (4) Skeleton and
animation data. Family 4 (280 files, about 20 M triangles) appears to be the
city tiles; family 15 (815 files) and 13 (222 files) have no draw records
and are unidentified.

## Local dump survey (2026-10-09)

Surveyed `E:\Games\infam\CUSA00004` read-only with the original inventory
tool. No game files were copied into this project.

- The folder contains 1,913 files totaling about 29.02 GiB.
- `sce_sys/param.sfo` reports `TITLE_ID=CUSA00004`, `APP_VER=01.00`, and
  `VERSION=01.07`. These are separate SFO fields; do not infer the exact patch
  state from `APP_VER` alone.
- `eboot.bin` and the two visible `sce_module` PRX files begin with the PS4
  SELF container signature. They are not Windows executables or plain ELF
  files as stored here.
- The largest content groups are 1,621 `.xpps` files (about 21.23 GiB), 159
  `.bsf` files (about 3.26 GiB), and 43 PSARC archives (about 4.50 GiB).
- `.xpps` samples begin with `KCAP`; the internal resource format is not yet
  understood. `.bsf` samples begin with an H.264 Annex B start code and contain
  an x264 encoder identifier. PSARC samples identify themselves as version
  1.4 with zlib compression, 30-byte table entries, and 64 KiB blocks.
- A full prefix scan confirms all 1,621 `.xpps` files begin with `KCAP`, all
  159 `.bsf` files begin with the H.264 start code, and all 43 PSARC files
  pass basic table-size bounds with the same header parameters.
- The PSARC name manifest was decoded in memory for all 43 archives. They
  contain localized `.wem` audio, music `.wem` files, and a few tiny text
  entries. The parser does not extract or write any archive contents.
- The `.xpps` scan found 31 distinct first-16-byte header families. The
  little-endian 16-bit value at byte 4 is 13 for all sampled files; the value
  at byte 6 varies. Those byte-6 groups correlate with names such as
  `world_seaport`, `imposter-world_seaport`, `lang_*_text`, and
  `lang_*_audio`, but their internal meaning is unknown. Six representative
  files share a little-endian `0x98` value at byte 24; this is a useful
  candidate header boundary, not yet a decoded format fact.
- In the common samples, the dword at byte 28 varies with the file family,
  the dword at byte 32 is zero, and the dword at byte `0xA0` varies with the
  following record area. These are recorded as raw offsets only; we have not
  assigned semantics to them.
- A 1 MiB prefix scan of representative `.xpps` files found no confirmed
  standard zlib stream or common image/container payload. This does not rule
  out compression elsewhere in a file or a custom codec.
- In `lang_english_text.xpps` (5,500,600 bytes), the first obvious printable
  region begins at byte `0x528`: a `Nil` token followed by 121 readable
  NUL-terminated identifiers (many `dialogue_*` and `a_et_*`). Short zero
  padding appears between some names. A candidate subsequent binary region
  starts near `0x104d`; the first 32 bytes there do not decode as text. Human
  dialogue text becomes visible again around `0x10a4`. These are observed
  byte boundaries, not yet proven table semantics. A read-only probe now
  reports such candidate string runs without extracting the resource.
- French and Russian text resources have the same initial identifiers, the
  same `0x528` start, and the same candidate end at `0x104d`. Dialogue text
  starts at `0x10a4` in all three but differs by language. Their binary region
  also differs by language. This repeated layout is evidence of a shared
  index/record scheme, but we have not established whether the binary values
  are offsets, lengths, or something else.
- The smaller `lang_english_text_p.xpps` resource (59,284 bytes) has a similar
  string-first layout: 15 initial key-like strings start at `0x160`; repeated
  dialogue strings then appear adjacent to key-like identifiers such as
  `m_paper_chase_03_hro`. Heuristic counts are 401 pairs in English `_p`, 422
  in French `_p`, 415 in Russian `_p`, and 4,797 in the main English text
  resource. Across the three `_p` files, the common short gap lengths are 9
  and 10 bytes and share recognizable prefixes/suffixes. Examples include
  `00 01 00 00 00 64 00 08 00` and
  `00 00 01 00 06 00 6d 00 08 00`; the variable fields change between
  records and languages. The Windows inspector displays these raw gap bytes.
  Pair association and field meanings are still unverified.
- Comparing English, French, and Russian `_p` resources yields 51 key names
  with candidate 9/10-byte gaps in all three. Tested 16-bit little-endian
  interpretations of gap bytes against each paired text's UTF-8 byte length
  and Unicode character count; they do not correlate at the tested positions
  (the best nonconstant match was 5/307). This weakens the simple â€œtext
  lengthâ€ explanation but does not rule out other encodings or fields.
- A bounded integer-array probe tested 2-, 3-, and 4-byte values, both
  byte-orders and alignments, against printable NUL-string locations. The
  candidate 87-byte region `[0x104d, 0x10a4)` produced at most 4/43 hits, and
  the displayed hits point to unrelated key-like strings. This does not
  support a plain fixed-width string-offset table; a packed or indirect
  structure remains possible.
- `sce_sys/playgo-manifest.xml` declares 71 install chunks, with 28 in the
  initial scenario. This shows the console package expects staged content
  availability; a PC loader will need a deliberate strategy for streaming
  large world/resource data.
- The PSARC header appears regular enough for a small original read-only
  parser. Its TOC/data layout still needs validation against this game's
  archives before relying on it for content loading.

These observations establish that the dump has a large custom resource layer
plus PS4 executable modules. They do not reveal game source code or make the
game directly runnable as a PC application.

## What a native implementation would need

1. **Executable research:** document the PS4 SELF and PRX metadata and map
   behavior at runtime. This stored EBOOT is a SELF container, so a normal PC
   compiler cannot consume it. Any future executable analysis must remain
   local and based on independently documented observations.
2. **Content pipeline:** decode or recreate loaders for the custom `.xpps`
  resources and the PSARC archives. Preserve the source dump; emit only
  documented metadata during research.
3. **Platform layer:** provide PC equivalents for the PS4 services the game
   depends on (file I/O/streaming, input including touch/gyro, audio, timing,
   memory, and graphics).
4. **Game behavior and renderer:** recreate the proprietary engine/game logic
   and render path. This is the bulk of a native port and is far beyond a
   control patch or a thin launcher.

## PSARC entry validation (2026-10-09)

Added `tools/validate_psarc_archive.py`. The validator reads a local PSARC TOC,
then processes each entry one block at a time, accepts stored blocks as raw
bytes, and checks deflate blocks against the declared uncompressed block size.
It checks entry/block-table and payload bounds and discards each decoded block
immediately. It never writes or extracts archive contents. This validates the
observed block layout and decoded lengths; it does not validate filename
hashes, audio payload semantics, or a cryptographic checksum.

The full pass over all 43 archives completed successfully: 39,342 entries,
4,805,853,741 decoded bytes (discarded), 97,569 stored blocks, and 48 deflate
blocks. Each non-empty entry decoded to its declared length. The empty/minimal
localized archives were included. No archive contents were written to disk.

Added `tools/probe_psarc_entry_formats.py` to inspect bounded decoded entry
prefixes in memory, then discard them. In `english_a.psarc`, the manifest plus
1,450 media entries were scanned: all 1,450 begin with `RIFF`/`WAVE`, and all
RIFF-declared file sizes match the PSARC entry sizes. Scanning up to 64 KiB per
entry found `fmt ` and `data` chunks in all 1,450; 1,253 also have a `vis0`
chunk. The `fmt ` tag is `0xffff`, with observed groups of 829 mono/48 kHz,
512 mono/24 kHz, 99 six-channel/32 kHz, 6 stereo/32 kHz, and 4 mono/32 kHz.

In `english_a_p.psarc`, 131 of 132 entries are RIFF/WAVE and all 131 declared
sizes match. All have `fmt ` and `data` chunks; 126 start with `vis0` and 5
with `fmt `. The `fmt ` groups are 126 mono/48 kHz and 5 six-channel/32 kHz.
In `music_a.psarc`, 68 of 69 entries are RIFF/WAVE; all 68 sizes match, all
have `fmt `/`data` chunks, and all report four channels at 48 kHz. These are
local structural observations only and do not decode audio.

The entry-format probe now reports chunk order and compact data-prefix counts.
In `english_a.psarc`, a 64 KiB prefix scan resolved all media chunk directories:
1,253 entries follow `vis0 -> fmt -> data` and 197 follow `fmt -> data`.
All 1,450 have a 66-byte `fmt ` chunk with tag `0xffff`, zero block-align/bits
fields, and a 48-byte extension. Their first eight `data` bytes fall into four
groups that correspond to the observed channel/rate groups; for example,
829 mono/48 kHz entries share one prefix, and 512 mono/24 kHz entries share
another. Across all entries, 1,432 distinct extension fingerprints were seen
among 1,450 chunks. In the `_p` archive, the two observed data-prefix groups
also align with its mono/48 kHz and six-channel/32 kHz groups. These patterns
help partition the format, but do not establish the meaning of `vis0`, the
48-byte extension, or the codec bitstream.

Audiokinetic documentation states that `.wem` is used for streamed and
converted media regardless of encoding, so the extension by itself does not
identify the codec ([Wwise 2011.2.2 release notes](https://www.audiokinetic.com/download/documents/Wwise_v2011.2.2_ReleaseNotes.pdf)).

The native Windows asset inspector now recognizes the 32-byte PSARC header and
displays version, compression tag, TOC and entry sizes/counts, nominal block
size, flags, table/file bounds, candidate block-size table length, and whether
the complete TOC fits within its 16 MiB read limit. It only reports header
structure in the GUI; it does not extract or decompress archive files. The
Release build succeeded with zero warnings/errors after disabling Release PDB
generation to avoid an installed Visual Studio `MSPDB140.DLL` mismatch.

## Immediate next milestone

The next research step remains decoding one non-text `.xpps` family from
cross-file observations; the current zero-window comparisons do not expose
renderable data. Inspect full resource headers and candidate regions across
same-family files, then implement a parser only when a field's behavior is
supported by independent observations. In parallel, map the WEM RIFF chunks
fully and identify the encoding without relying on the filename or a single
format tag. Keep the original dump unchanged and do not copy game assets into
this repository or distribute them. A playable result should not be claimed
until original runtime code and rendering are actually reimplemented.

## World-resource variant comparison (2026-10-09)

Added `tools/compare_xpps_variants.py`, a bounded, read-only comparator for two
`.xpps` files. By default it reads at most the first 32 MiB of each file and
reports file sizes, common prefix length, first differing offsets, and equal
fixed-size windows. It writes no extracted data. Window equality is only a
byte-level observation; it does not establish record or codec boundaries.

Observed comparisons of `spec-world_seaport(blustery).xpps` against all six
other variants (`night`, `candy`, `dismal`, `early_morning`, `hazy_sunset`,
and `prototype`; all files 163,249,624 bytes): every pair has the same result
in the first 32 MiB. The first 120 bytes are
identical, bytes beginning at `0x78` differ, and 47 of the 512 aligned 64 KiB
windows are identical. Early equal windows include
`0x70000..0x80000`, `0x120000..0x130000`, `0x1d0000..0x1e0000`, and
`0x280000..0x290000`. Equal windows recur at near-regular intervals of about
`0xB0000` in the sampled prefix. This regularity is an observed comparison
pattern only; the windows must not be called chunks or records without
independent format evidence. Extending the `blustery` vs `night` comparison to
128 MiB gives 188 equal 64 KiB windows out of 2,048. At 4 KiB granularity,
7,332 of 32,768 windows match through that same 128 MiB prefix; all 7,332
matching windows are entirely zero bytes, with none containing nonzero data.
The equal-window pattern is therefore shared zero-filled space in these
samples, not evidence of common rendered payload. The exact purpose of those
zero ranges is unknown. This correction supersedes the earlier inference that
the regular windows might reflect reusable asset blocks.

For `imposter-world_seaport(blustery).xpps` versus its `night` variant and
`sh-world_seaport(blustery).xpps` versus its `night` and `candy` variants
(each pair has equal file sizes), the first 120 bytes also match and the rest
of the compared 16 MiB prefix differs at every byte-aligned 64 KiB window.
These file families therefore exhibit different variant-difference patterns,
but no internal field or payload semantics have been decoded. The next useful
check is to inspect byte ranges immediately around the zero-filled gaps and
compare the nonzero portions of distinct `.xpps` families; no world payload
format has been decoded yet.

## KCAP candidate-region census (2026-10-09)

Added `tools/probe_xpps_candidate_array.py` as a read-only hypothesis probe.
It treats little-endian `u32@0x1c` as a candidate byte offset, `u32@0xb0` as
a candidate row count, and examines `count * 12` bytes as raw triples. Across
all 1,621 local `.xpps` files, the calculated region stays within file bounds
and the candidate offset is 4-byte aligned. 1,578 offsets are at or above
`0xb4`; 28 resources have a zero candidate count. Fifteen nonempty regions
start below `0xb4`, in small `#tandem#0`-named resources, so `0xb4` is not a
universal header boundary. The raw row values and zero-row counts vary widely
by file family. These bounds and alignment results support a useful inspection
hypothesis, but do not establish that every such region is a table or give the
triples any semantics.

Four byte-pattern samples show the candidate 12-byte grouping clearly in
world, imposter-world, sh-world, and spec-world resources, including recurring
field values and values that resemble offsets. This is still only a byte-level
observation; no pointer interpretation is used by the inspector. The native
Windows asset inspector now reports the raw KCAP candidate offset/count,
alignment and bounds, and up to three first and three last triples, when the
whole candidate region is inside its 16 MiB prefix. It labels the rows as
undecoded raw values and writes nothing. The Release build completed with zero
warnings and errors. GUI runtime display has not been visually verified.

An exact aligned-word census of the first `0xb4` bytes is available in
`tools/map_xpps_header_words.py`. The family-3 samples (`world_seaport` and
`world_village`, 2 resources) share words at `0x00..0x18`, zeros at `0x20` and
`0x24`, and zero-filled words through `0x74`; candidate region offset at
`0x1c`, word `0x28`, word `0x2c`, bytes `0x78..0x87`, and word `0xa0` vary.
The family-4 sample group (280 resources) has constants at `0x00..0x08`,
`0x18`, `0x20`, and `0x24`; values at `0x1c`, `0x28`, and `0x2c` vary. These
are raw prefix observations only: `0xb4` is a scan window, not a proven fixed
header size, as the 15 pre-`0xb4` candidate regions demonstrate.

The candidate rows are heterogeneous. A broad check of the raw relation
`u32[2](i+1) == u32[2](i) + u32[1](i)` matched only 7,788 of 198,704
nonzero-related adjacent pairs across all resources. In `a1.xpps`, however,
rows 0 through 8 form a contiguous run of nine matches; several world rows form
shorter runs. That local pattern is a useful lead but does not establish a
universal row layout or field semantics.

Added `tools/probe_xpps_candidate_payloads.py` to fingerprint at most 256 bytes
at each distinct third-word value that is in-file, 16-byte aligned, and after
the proposed row region. In `a1.xpps`, 63 values meet this filter; in
`world_seaport.xpps`, 153 do. Their next-distinct-start spans and prefix
entropy vary widely, and no zstd frame, LZ4 frame, or valid zlib header was
found at these filtered starts. This is not evidence that the data is
uncompressed: raw LZ4 and Oodle have no reliable generic magic check in this
probe, and the candidate starts themselves remain unproven.

The name-matched `reggie_truck.xpps` (family value 8, 6,319,320 bytes) is a
promising small geometry candidate. Its proposed row region is 52 triples;
rows 0 through 9 contain a continuous run of ten instances where
`third_word[i] + second_word[i] == third_word[i+1]`. For rows 0 through 8,
the second word is 96 bytes and the third word advances by 96; row 8 begins a
larger 0xdd40-byte region. Later rows are heterogeneous, including zero fields
and values that do not behave like simple byte offsets/sizes. The candidate
payload at `0x22eb0` starts with a count-like value 5 and five 16-byte records;
one of their words points to `0x5cb200`. Bytes at that location show structured,
repeating 16-byte patterns but no identified vertex format. These observations
make this asset worth pursuing, but do not yet establish a mesh parser or prove
that the candidate row interpretation is complete.

Added `tools/classify_xpps_row_ranges.py` to sample at most 4 KiB per
block-like candidate row (configurable, capped at 1 MiB) and report row word,
range bounds, sample entropy, prefix bytes, and common container/frame
signatures. Sampling is read-only and in memory. On `reggie_truck.xpps` and
`undercover_van.xpps`, rows 0â€“10 form contiguous runs: eight 96-byte ranges,
one moderate-sized range, one large range, and one final smaller range. The
initial descriptors differ between the two assets, so matching row positions
do not by themselves prove matching payload types. `reggie.xpps` has the same
contiguous first ten boundaries, but the broad filter also selects later
false-positive-looking rows with repeated offsets and implausible overlaps;
those must not be treated as payloads. `world_seaport.xpps` yields eight
candidate rows and five adjacent boundaries, with gaps and different row
words. None of the sampled ranges begins with a recognized DDS, PNG, RIFF,
zstd, LZ4-frame, or KTX signature. No verified general vertex/index layout has
been identified.

The strongest new geometry lead is row 10 (`word0=0x00120100`) in those same
three family-8 resources. Added `tools/probe_xpps_small_index_runs.py`, which
reads that bounded candidate range and reports consecutive 16-bit runs under
a configurable value threshold. It found repeated compact index-like patterns
in all three files: `reggie_truck` includes 24 values with 14 distinct indices
(0â€“13), `undercover_van` includes 18 non-padding values with 10 distinct
indices (0â€“9), and `reggie` has several longer runs with indices starting at
zero. In `reggie_truck`, the first run is `[0,1,2, 3,1,0, ...]`, consistent
with paired triangles; corresponding runs in the other assets also show
repeated triangle patterns. The heuristic includes padding zeros and can match
unrelated low-valued data, so this is strong evidence for candidate 16-bit
index data, not a decoded index-buffer format. Added
`tools/export_xpps_candidate_mesh.py`, which exports one manually selected
row/run to a separate OBJ using signed 16-bit triples divided by 32767 as
positions and the selected u16 values as six triangles. It produced a
10-vertex preview from `undercover_van.xpps`, row 10, row-relative index offset
`0x3c`, count 18; a second 12-vertex candidate and a 14-vertex
`reggie_truck.xpps` candidate were also exported. These interpretations remain
experimental: scale, attributes, and relation to neighboring data are
unverified. The D3D runtime now accepts an OBJ path and fits it in the rotating
scene; its default cube remains available. The build succeeded with zero
warnings/errors. User screenshots confirm the previews render and rotate, but
show thin/spiky abstract surfaces rather than recognizable vehicles. This
verifies the OBJ pipeline only, not the candidate geometry interpretation.
The mesh-rendering milestone remains open.

A follow-up bounded probe, `tools/probe_xpps_mesh_batch_layouts.py`, compared
manually selected index-like spans against candidate preceding-vertex windows.
In `undercover_van.xpps` row 10, the span at `+0x3c` implies 10 vertices; a
6-byte record window occupies `+0x00..+0x3c` without overlap. A second span at
`+0xcc` implies 12 vertices; an 8-byte record window occupies `+0x6c..+0xcc`,
after the first span and its apparent padding. The candidate exporter now
supports 6- or 8-byte records, reading the first three signed 16-bit values as
normalized xyz. The 8-byte hypothesis yielded five nondegenerate triangles
out of six. Other strides also fit by length, and the row contains repeated
patterns, so these alignments do not prove stream boundaries or format. The
second exported OBJ is another diagnostic fragment, not a confirmed van mesh.

## Game shaders (2026-10-09)

The game's compiled GPU shaders are inside the packs: GCN machine code
ending in `s_endpgm`, then an input-usage table, then an `OrbShdr` footer
(version byte 7; dword at +8: bits 2..5 type, bits 8..31 code length in
bytes; +12 usage-table offset in dwords; +13 usage slot count; +16 two hash
dwords). Code starts `length` bytes before the end of the last `s_endpgm`
and opens with `s_mov_b32 vcc_hi, <literal>`. A shader can contain several
`s_endpgm` (early exits), so it must be decoded over its whole length.

`tools/gcn_disasm.py` (own decoder, written from AMD's public Sea Islands
ISA reference) and `tools/xpps_shader.py` decode them. Whole-dump survey:
10,374 unique shaders (by hash and length): 1,986 pixel, 339 vertex, 8,045
with no exports (compute shaders, fetch subroutines, buffer-writing
stages). They use 223 distinct opcodes. All decode cleanly except 4 in
`all_shaders.xpps` that use source operand 249, which base GCN2 does not
define. These are probably PS4 Pro variants. Next: material â†’ shader links,
the usage table â†’ resource bindings, a GCN â†’ HLSL translator, then the
engine's constant data (camera, lights, weather) from `eboot.bin`.

### Shader objects and the translator (2026-10-09)

Shader code sits in section type 0x11. Vertex/pixel shaders are referenced
from type-0x0B shader objects, compute shaders from type-1 sections, through
kind-4 relocations holding the code address. An object holds several VS/PS
pairs (passes). After each code pointer come that stage's GPU registers:
- PS: `PGM_RSRC1`, `PGM_RSRC2` (bits 1..5 = user SGPR count), `Z_FORMAT`,
  `COL_FORMAT` (world materials: 5 render targets, so a deferred G-buffer),
  `INPUT_ENA`, `INPUT_ADDR`, `IN_CONTROL` (interpolant count), `BARYC_CNTL`,
  `DB_SHADER_CONTROL`, `CB_SHADER_MASK`.
- VS: `PGM_RSRC1`, `PGM_RSRC2`, `VS_OUT_CONFIG`, `POS_FORMAT`,
  `PA_CL_VS_OUT_CNTL`, then a header word (byte 0 = input semantic count,
  byte 1 = output parameter count) and the word 0x12.
  - A usage table follows: `(type, API slot, user SGPR)` per word, e.g.
    type 0x1b = resource-table pointer at s12, type 0x17 at s2.
  - Then one word per input semantic `(semantic, first VGPR, components)`,
    starting at v4.
  - Then 2-byte `(semantic, parameter)` output pairs.

Vertex shaders start with `s_swappc_b64 s[0:1]`, a call into a fetch
subroutine that is not stored in the packs. The translator synthesises it:
semantic k is read from vertex buffer k through its V# (stride, data and
number format, destination swizzle) into the listed VGPRs. This matches the
shaders' uninitialised reads (v4â€“v6, v12â€“v14, v16â€“v18 for semantics 0, 4,
5).

`tools/gcn_to_hlsl.py` translates GCN to HLSL SM5:
- One HLSL invocation per lane; registers become `uint` locals.
- EXEC, VCC and compare masks become per-lane bools. EXEC guards are dropped
  before the first instruction that can change EXEC.
- Control flow becomes per-block reach flags plus `for` loops for back
  edges. Forward EXEC-only skip branches are ignored.
- T#, S# and V# are traced to the user SGPR or table offset they were loaded
  from. Each becomes an HLSL binding listed in a manifest comment.
- Constant and table memory is exposed as ByteAddressBuffers at the same
  byte offsets. Typed buffer loads decode the GCN data/number format and
  swizzle at runtime.

Results (fxc). Vertex shaders (vs_5_0, fetch synthesised): all 576 in `c31`.
Pixel shaders (ps_5_0):
- All pixel shaders in `c31` (576), `a15` (582) and `world_seaport` (47).
- 149 of 153 in `hero`, 149 of 154 in `all_shaders`. The rest use LDS
  (`ds_*`) or computed descriptors.

Generated HLSL is derived from the user's files and is not committed.

### Game shaders in the runtime (2026-10-09)

Material â†’ shader object: material +0x20 points to the shader object
(object +0x10).
- Local: an ILNK kind-0 relocation.
- Imported: an `XLNK` entry `{16-byte asset id, u64 patch site}`, resolved
  through the export hash table in a type-13 section of the library packs.
  Buckets are `{u64 entries, u64 count}`; entries are 32 bytes
  `{u32 hash, 16-byte id, u32 0, u64 target}`.
- All 299 `c31` materials resolve: 116 local, 183 from `core_common` /
  `core_seaport`.

Pass 0 of each object is the G-buffer pass (pixel shader writes 5 targets).

Usage entries are `(type, API slot, location, flags)`:
- Types: 0 resource (flags 3 = 8-dword T#, 0 = 4-dword V#), 1 sampler,
  2 constant buffer, 0x1b extended-table pointer, 0x17 vertex-table pointer.
- Location < 16 is a user SGPR; otherwise the entry is at extended-table
  dword `location âˆ’ 16`.
- The PS usage table has no count: it runs until the input-semantic pairs.
- Material texture *i* binds to the *i*-th texture slot the PS uses (list
  order). This holds for 230/299 materials; the rest have extra
  (engine-supplied) texture slots.
- Material +0x50 is the material constant-buffer V#, bound as PS cb13.

The per-instance record (VS buffer slot 0x11, or 0x1a in the main world
shaders), indexed by instance id, holds:
- bytes 0/12/24: normal-matrix rows
- bytes 36/52/68/84: rows that map the raw normalized position (x, y, z, 1)
  straight to clip space. The engine folds dequantisation, placement and
  camera into them.
- bytes 172+: a UV offset

`tools/build_shader_cache.py` writes the translated and compiled
main-pass shaders plus plain-text binding files to a local cache
(`%LOCALAPPDATA%\InfamousNative\shader_cache`). `runtime/game_shaders.cpp`
draws records with them into the 5-target G-buffer. The pack's data block
is uploaded as one raw buffer, so vertex streams, index buffers and
material constants are read exactly where the game's descriptors point.

Status:
- All 3,048 draws of `c31` render with the game's own shaders.
- Target 0 shows the surface colour correctly.
- 2,117 draws still read engine buffers that aren't reversed yet (VS
  0x23â€“0x2a, cb0; some PS cb0/cb12). Those are zero-bound, so targets 1â€“4
  are incomplete.
- Sampler states are stand-ins.

### Lighting pass and engine constants (2026-10-09)

The translator handles compute shaders:
- groupshared LDS: `ds_*` reads, writes and atomics; opcode 32 is
  `ds_add_rtn_u32`.
- `s_barrier` becomes `GroupMemoryBarrierWithGroupSync`.
- Thread-group and thread IDs come from `COMPUTE_PGM_RSRC2`: TGID_X/Y/Z_EN
  at bits 7â€“9 fill the SGPRs after the user SGPRs; TIDIG_COMP_CNT at bits
  11â€“12 sets the thread-id VGPRs.
- `image_store` becomes `RWTexture2D`.
- Buffer stores use `RWByteAddressBuffer`. A two-pass translation makes
  buffers that are written read/write everywhere.
- Result: 22 of 31 compute shaders in `all_shaders.xpps` compile. The rest
  use 64-bit multiply-add, GDS, `s_getpc` or f64.

Compute shader objects live in type-12 sections. After the code pointer:
`PGM_RSRC1`, `PGM_RSRC2`, `NUM_THREAD_X/Y/Z`, one word, then usage
entries. Usage type 0x04 is a writable resource (flags 3 texture,
0 buffer).

The game's tiled deferred lighting is `all_shaders` compute #1 and #2
(16Ã—16 threads, 2 KB LDS). #2 translates and compiles. What it does:
- depth t0 â†’ per-tile min/max in LDS â†’ light culling into LDS lists
  (`ds_add_rtn_u32`)
- per-pixel loads of t1â€“t5 and t8 (G-buffer and screen buffers)
- t19 and t20: screen masks
- t6 and t14: lookup tables
- t7, t13, t16â€“t18: LOD samples (probes and cube maps)
- light data in buffers t9â€“t12 and t15; constants in cb0
- results written to u0 and u2, with u1 a buffer

`tools/cb_catalog.py` lists every cb0 field the shaders read. Material
VS/PS read:
- byte 128: 4Ã—4 matrix
- bytes 144, 184 and 192 (192 = world offset added to the instance's
  world position)
- byte 204 (41 PS)
- bytes 208/212
- the PS-only block 324â€“392

Next: name each cb0 field from its use, find the level data the engine
builds the light, probe and volume buffers from, render the shadow passes
(passes 1â€“3 of each object are depth-only), then dispatch the lighting
shader.

### Object classes and lights (2026-10-09)

Every pack has a `CID ` chunk: `{u64 object data offset, u64 class id}`
per object (2,027 in `c31`).
- Class ids are generated 64-bit ids, not name hashes.
- The executable holds a sorted `{u64 class id, u64 index}` table (~4,000
  entries) and an array of class-name strings indexed by that value.
- `tools/xpps_classes.py` names every object's class from the user's own
  `eboot.bin` (plaintext fSELF; LOAD segments mapped through the SELF
  segment table). Most names fit their contents: VEHICLE_DATA,
  AMBIENT_SOUND_DATA, ROAD_NETWORK_DATA, HAZARD_VOLUME_DATA, FX_* passes.
  A few are clearly wrong, so the index â†’ name mapping is not exact
  everywhere. The `sh-world_seaport(<weather>)` packs hold SHADER objects.

**Correction (2026-10-10):** the class names in this section were off by
two. `xpps_classes.Executable.cstr(0)` read the ELF interpreter path, so
two null entries were counted before BASIC. With the fix, the class
called LIGHT_DATA below is really AMBIENT_SOUND_DATA (0x24d â†’ names[0x24f]),
and its runtime class (0x4d) is AMBIENT_SOUND, which is why it spawns
sounds. The real LIGHT / LIGHT_DATA are indices 0x4b / 0x24b (id
0x763833f02f2195c5).

`LIGHT_DATA` [read: AMBIENT_SOUND_DATA] (19,189 across the city, 57 in
`c31`) is an entity record of 176 bytes:
- +0x08 instance id
- +0x20 slot in the pack's object index
- +0x28 flags (0x0102ffff)
- +0x50 scale, +0x60 rotation quaternion, +0x70 translation (cm, tile/parent
  local)
- +0x88 property list (count at +0x90): `{u64 key, f32 value, u32 0}`.
  Keys are data-defined, not in the executable. Values look like curve or
  keyframe times.
- +0xa0 bounds, mostly zero

No colour, intensity or radius has been found in the record yet.

The tiled lighting compute shader reads 176-byte light records from its
light buffer (t9), with the light index Ã— 0xb0:
- +0 position (float3)
- +12 attenuation scale
- +28 attenuation bias (attenuation = bias + scale Ã— distance)
- +44 light type (int, compared with 2 and 3)
- +48 direction (float3) and cone scale
- +64 more cone/range terms
- colour etc. presumably in the rest

Next: find where each light's colour, intensity and radius come from.
Candidates: light-type assets keyed by the property ids, or light-volume
draws whose material constants carry them (FX_DEFERRED_LIGHT_POSITION /
CAPSULE shader objects exist in the core packs).

### Light source hunt, continued (2026-10-09)

- Light-volume draws: `FX_DEFERRED_LIGHT_POSITION` / `_CAPSULE` are global
  effect objects in `all_shaders` / core packs (one or two variants each),
  not per-light materials, so per-light colour is not stored in material
  constants.
- `eboot.bin` can be disassembled: rebuild an ELF from the fSELF's LOAD
  segments with section headers, then run Visual Studio's
  `llvm-objdump -d -M intel` (both outputs in the scratchpad, never in the
  repo).
  - PT_SCE_RELRO data holds per-class type-info records:
    `{index, index, name/type, factory, destructor, ...}`.
  - The vtable pointers are filled by R_X86_64_RELATIVE (type 8)
    relocations.
- Data factory for LIGHT_DATA (0x24d) at 0x2d2c10: allocate 0xb0, run the
  entity-data constructor, zero +0x90/+0x98/+0xa0. The 176-byte pack record
  is the whole data object.
- Runtime class LIGHT (0x4d): factory 0x2c5ee0, object 0x2e0 bytes,
  constructor 0x5b0c0, vtable at 0xcc9cd8+0x10.
  - Its activation (0x5b190) picks a random entry from the data's
    `{u64 id, f32 cumulative weight}` list and spawns that id through
    0x483410 â†’ 0x47e500, a binary search over a sorted id table.
  - The ids live in a sorted table in `common_sound.sprig.xpps`: they are
    sounds (e.g. a lamp hum).
  - Every other CLight method only moves or stops that sound.
  - Conclusion: LIGHT_DATA/CLight is a gameplay lamp, not the renderer's
    light source.

Next: trace the code that dispatches the tiled lighting compute shader and
fills its 176-byte light buffer back to where its lights come from
(candidates: LightManager, CFxDeferredLight*, light rigs inside model
assets).

### Where the city's lighting comes from (2026-10-09)

- The unnamed classes are core render resources:
  - `ee8b6607â€¦` = material (464 bytes, texture list, cb V#) and shader
    objects (284 bytes)
  - `ee8b65e0â€¦` = compute-shader descriptors
  - `ee8b65deâ€¦` = texture descriptors
  - `c0ea2ddcâ€¦` = a shader-program table in `all_shaders` that references
    the tiled-lighting compute objects
- Runtime FX data classes (FX_DEFERRED_LIGHT, _POSITION, _SPOT,
  _SPOT_BEAM, _CAPSULE) have type-info and factories at 0x2d9960â€“0x2d9b90.
- No per-light colour data was found in the tile packs. The point/spot
  light buffer of the tiled pass is probably filled by dynamic gameplay
  lights.
- The city's look most likely comes from:
  - the sun
  - baked ambient lighting: `sh-world_seaport(<weather>)`, 27 type-23
    sections of packed half-float data, likely the AmbientLightVertexStream
    read by the world VS buffers 0x27/0x28
  - specular probes: `spec-world_seaport(<weather>)`, 229 cube-map T#s
    (type-3 sections, 128-byte records with small float coefficients)
  - emissive materials

Next: decode the `sh-` blobs against the world VS reads (buffers
0x23/0x24/0x27/0x28, instance bytes 180/184), then the `spec-` probes and
the sun/sky (SKYBOX_DATA, sky packs).

### Ambient light volumes (2026-10-09)

`sh-world_seaport(<weather>)`: 233 objects in type-23 sections, laid out
as:
- +0x00 0
- +0x08 pointer to the data (object + 0x30)
- +0x10 count (~150â€“6,800)
- +0x18 16-byte asset id
- +0x28 data size

The data is packed half-float SH. Tiles reference them through one object
of an unnamed class (`b26a3a71â€¦` in `c31`, probably the engine's
SAmbientLightProbes). Each entry holds:
- a bounding box (cm, w = 1)
- two counts (e.g. 10,693 and 498)
- the 16-byte `sh-` asset id
- three small floats (e.g. 0.00125/0.0008/0.002, likely inverse cell
  sizes)
- three floats (e.g. 8.25/8.94/1.16)
- a pointer

Next: decode the blob layout (probe grid / SH order) by matching the world
VS's reads (buffers 0x23/0x24/0x27/0x28/0x29/0x2a; instance bytes 180/184)
and bind the real data.

Volume table object (`b26a3a71â€¦` in `c31`, one per tile): entity base
(identity transform), then:
- +0x80 `(ptr, 1746)`: matches the count of the referenced `sh-` object
- +0x90 `(ptr, 27)`: equal to the number of `sh-` data sections
- +0xa0 `(ptr, 10743)`
- +0xb0 `(ptr, 1)`: volume entries, each:
  - bbox min/max (cm)
  - u32 10693, u32 498
  - the `sh-` asset id
  - float3 0.00125/0.0008/0.002
  - float3 8.25/8.94/1.16
  - `(ptr, 0x1000)` to a 4 KB grid of u16 values (0x1990, 0x1d3c, â€¦),
    probably probe indices per cell

The world VS lighting path (indices through instance +184 and a per-vertex
format-x stream, float4 tables) has to be matched against these lists to
bind them.

### Baked ambient = tetrahedral SH light probes (2026-10-09)

World VS lighting path:
- Instance bytes 184/188: volume record index and per-vertex base.
- Per-vertex format-x stream (vertex id + base): tetrahedron index.
- Volume record (stride â‰¥ 76): 4Ã—3 matrix at +0..48; bases at +64
  (tetrahedra), +68 (SH), +72 (probes).
- Tetrahedron data: four probe indices (format xyzw) and three float4
  barycentric rows.
- Probe data: positions (float3) and SH vectors (index Ã— 6 / Ã— 3 reads).

Tile volume object (`b26a3a71â€¦`):
- +0x80: probe positions, float3 Ã— 1,746 (`c31`)
- +0x90: 27 unit vectors
- +0xa0: tetrahedra Ã— 10,743, 16-bit probe indices plus neighbour
  indices. The neighbours allow a point-location walk, so per-vertex
  tetrahedron indices and barycentric matrices are probably computed at
  load (deterministic).

`sh-world_seaport(<weather>)`: per volume, `count` probes Ã— 56 bytes =
27 half-floats (L2 SH, 9 coefficients Ã— RGB) + 1 pad. The night values are
small, as expected.

### Probe volume fully decoded (2026-10-10)

All checks are in `tools/xpps_probes.py`. Volume object (class
`0xb26a3a7156dd5cae`), for `c31`:
- +0x80: 1,746 probe positions, tile space (cm, z up). This is the same
  frame as the placed meshes: 99.6% of 24k sampled vertices fall inside
  the hull.
- +0x90: hull normals, float3 Ã— 27. The hull probes are exactly probes
  0â€“26, and every normal is an outward unit vector.
- +0xa0: tetrahedra, 16 bytes each: u16 probe[4], u16 neighbour[4].
  - Neighbour j lies across the face opposite probe j (42,972 of 42,972
    links checked).
  - 10,693 real tetrahedra, all positively oriented, then 50 ghost
    tetrahedra with probe[3] = 0xffff.
- +0xb0: pointer â†’ pointer â†’ per-tetrahedron matrices, 3 Ã— float4 each.
  - Real tetrahedra: inverse affine frame, so b_i = row_iÂ·(p,1) and
    b3 = 1 âˆ’ Î£b. This matches an independent computation.
  - Ghost tetrahedra: row0 = hull-face plane (n, d), row1 = per-corner
    scales, row2 = extrapolation coefficients.
- +0xc0: bbox; +0xe0: u32 real tetrahedra, u32 498 (unknown);
  +0xe8: `sh-` asset id; +0x100: scale = 16 / extent; +0x110: bias =
  âˆ’min Ã— scale.
- +0x120: (ptr, 4096) start-tetrahedron grid, 16Â³ cells, x fastest.
  3,900 of 4,096 cells start in the tetrahedron containing the cell
  centre; the mean walk is 0.05 steps.

`sh-` object: {u64 0, data pointer (= site + 0x28), u64 count, 16-byte
id, u64 ?}. Per probe: 7 Ã— half4. The 28th value is per-weather, not
padding (night 1.0, hazy sunset 0.65).

World VS inputs (`626a8846â€¦` and others):
- Engine buffers come through the extended user-data table at
  +0/16/32/48/64/80/96:
  - 0x24 tetrahedra (uint 16Ã—4 fetch)
  - 0x26 probe positions
  - 0x27 hull normals
  - 0x28 SH (half4 fetch, index = (SH base + probe) Ã— 7 + k)
  - 0x29 volume record
  - 0x2a per-vertex tetrahedron (index = vertex id + instance +188)
  - cb0 (+192 is a float3 added to the tile-space position)
- 0x23 (user SGPRs 8â€“11): the tetrahedron matrices.
- Volume record: columns x/y/z at +0/16/32, translation +48, bases
  +64/+68/+72.
- Per-vertex weights are max(0, b), renormalised. Outside the hull, the
  shader fades with saturate(2 âˆ’ 0.001Â·t).
- The only value not stored in the data is each vertex's tetrahedron. The
  runtime locates it with the stored grid and neighbour walk.

Runtime: `runtime/light_probes.*` plus `GameShaderRenderer::SetProbes`
bind all of this (`--weather <name>`, default blustery). Built and tested
on 2026-10-10:
- Engine buffers bound as zero fell from 13,246 to 4,999 per frame.
- G-buffer target 4 carries the baked ambient. It differs between
  weathers on 3,820 of 3,839 lit samples: blustery gives a soft lit city,
  night is near black apart from emissive signs.
- The `sh-` packs have no draw records, so they load with
  `xpps::Load(..., data_only)`.

Not yet done: the meaning of the 28th SH value and the count 498; the
cb0 +192 offset (zero for a lone tile).

### G-buffer layout and the tiled lighting inputs (2026-10-10)

Method: `tools/gcn_taint.py`, a forward taint of texture components and
cb fields to exports and stores. It was run on the world PS (`c31`
material 0x445f00) and on the lighting CS (all_shaders compute #2,
`--compute` in `gcn_to_hlsl.py`). Each CS input's decode was then read
from its first consuming instructions.

World PS exports (all four half-floats per target):

| Target | Contents |
| --- | --- |
| MRT0 | albedo rgb (material texture 0 Ã— colour constants), w = 0 |
| MRT1 | xy = normal (normal map in the vertex tangent frame, octahedral); zw = interpolated vertex data |
| MRT2 | x = a vertex scalar; zw = specular/gloss from mask textures Ã— cb13+0/+4 |
| MRT3 | material constants cb13+128..136 (rgb) |
| MRT4 | baked SH ambient from the probe path (rgba) |

Lighting CS (16Ã—16 tiles), by T# API slot:

| Slot | Contents |
| --- | --- |
| T#0 | depth (zero = skip); per-tile min/max in LDS |
| T#1 | bit flags (bits 0 and 2), engine-made |
| T#2 | MRT0: sRGB â†’ linear (x/12.92 or pow(xÂ·0.9479+0.0521, 2.4)) |
| T#3 | MRT1.xy: 2xâˆ’1, octahedral normal decode |
| T#4 | MRT2: z sRGB-decoded specular, w gloss â†’ specular power polynomial, x kept per pixel |
| T#5 | MRT4: HDR ambient, max(cb, Â·), Rec.709 luminance |
| T#8 | added to the final result (fits MRT3 or previously accumulated light; unconfirmed) |
| T#19, T#20 (array) | per-pixel scalars multiplying the light (shadow/occlusion candidates) |
| T#6, T#7 | sampled at computed coordinates |
| T#14 | sampled .xy, used as scale/bias (environment-BRDF lookup) |
| T#13, T#16, T#17, T#18 | arrays: reflection probes and shadows |

Buffers 9â€“12 and 15 hold lights; UAV0 receives the per-tile light lists.
The outputs are images at UAV slots 0/2 (lit) plus a copy. The CS's cb0
is its own pass block (offsets 0â€“220; +144.. holds the camera position).

The per-weather lighting values are not constants in the executable. The
script system sets them through named parameters (EXPOSURE, SKY_BRIGHTNESS,
DIRECTIONAL_LIGHT, AMBIENT_BRIGHTNESS, AMBIENT_SH_BRIGHTNESS, HAZE_*,
BLOOM_*, CSMn_*, etc., names at eboot 0xa9b600+). Each weather has a
`skydome_<weather>.sprig.xpps` to decode for them. Caution:
`xpps_classes.py` names look misaligned on that pack.

### Lighting cb0 fields and the weather scripts (2026-10-10)

Lighting CS cb0, by first use (`gcn_taint.py --compute 2 --uses cb0+`):

| Offset | Use |
| --- | --- |
| +0..8 | vector for the tile setup |
| +12 | int |
| +16/+20 | int pixel origin added to thread coordinates |
| +24 | last light index (clamps the light loop) |
| +32..+92 | 4Ã—4 matrix (rows +32/+48/+64, translation +80) mapping screen + depth to position |
| +96/+100 | depth linearisation (aÂ·d + b) |
| +112..+120 | position subtracted after the matrix |
| +124 | specular multiplier |
| +128/+132 | saturate scale and bias |
| +136/+140 | used near the probe sampling |
| +144..+152 | camera/sun vector (normalised view vector) |
| +156 | multiplier on T#6 rgb |
| +160..+168 | rgb colour |
| +172 | ambient floor (max with T#5) |
| +176..+208 | 8 coefficients plus a constant (SH-like) |
| +212 | scalar |

The engine fills these per frame. The code that does so is not found yet:
the stores found so far at those offsets are constructors.

Weather settings are script code:
- **Command table** (eboot, 3,324 records of 0x60 bytes, around file
  0xd22ca0): name, u64 hash, settings-object offset (+0x28), handler
  (+0x30). Each handler stores its float at that offset, e.g.
  AMBIENT_BRIGHTNESS â†’ +0xf0.
- **Bytecode** lives in type-1 sections. Calls are linked by {site,
  0x526774fd2a2908ad, hash} entries. The op word is {u16 length in
  half-words from the record start, u16 kind}, preceded by the operand.
- `world_seaport.xpps`: section 69 holds six weather blocks, each opening
  with LOCAL, in the order of its weather table (dismal, hdr_night,
  sunset_candy, prototype_001, blustery, early_morning). That order is
  inferred, not proven. Section 156 is hazy_sunset.
- `tools/xpps_script.py` lists the calls.

Consistent values per weather:

| Weather | EXPOSURE | MID_GREY | AMBIENT_SH_BRIGHTNESS | SKY_BRIGHTNESS |
| --- | --- | --- | --- | --- |
| dismal | âˆ’8.6 | âˆ’1 | 1.25 | 0 |
| night | âˆ’6 | âˆ’3 | 1 | 0 |
| candy | âˆ’11.75 | âˆ’2.2 | 3 | 0 |
| prototype | âˆ’15 | âˆ’1 | 1 | 0 |
| blustery | âˆ’8 | âˆ’1.25 | 1.25 | 1 |
| early_morning | âˆ’8.4 | âˆ’1.5 | 0.8 | 0.25 |
| hazy_sunset | âˆ’12 | âˆ’1.9 | 2.5 | 1 |

Not yet exact:
- Operands that are not plain 4-byte immediates (CLOCK_TIME, LOCAL,
  some 8-byte values) need the script interpreter's opcode semantics.
- DIRECTIONAL_LIGHT (sun) calls are in `core_common.sprig.xpps`, not the
  weather scripts.

### Hunting the lighting dispatch and the script VM (2026-10-10, in progress)

Leads:
- Compute-shader objects carry a 64-bit id at +8. The lighting CS (object
  0x313c0) has id 0xc7cc8f984a9b099d. The executable loads it with a
  `movabs` at 0x16bc39, inside the constructor 0x16bc30 of the lighting
  effect class:
  - vtable 0xcd5c30 + 0x10 (in PT_SCE_RELRO, now mapped by
    `xpps_classes.Executable`; entries need the RELATIVE relocations to read)
  - shader reference at +0x8 (initialised by 0x169be0(hash))
  - second shader reference at +0x1d8 (id 0x8adde6c1666c6da0), flag word at +0x1d0
  - methods between 0x16bd10 and 0x16ee70
  The same id appears again at 0x16e195 (a static instance at 0xe17f90).
- 0x16c430 (6 KB) is camera/math work, not the dispatcher.
- Engine descriptor tables look generic (filled from usage tables). The
  cb0 block is not filled at fixed offsets of one base register anywhere
  we searched (stores and stack blocks checked).
- Commands with type word 0xa have no handler. Their +0x28 value (EXPOSURE
  0x2d4, MID_GREY 0x2dc, SKY_BRIGHTNESS 0x2d0) is never read as an object
  offset directly, so the settings are probably copied before use.
- The script link class id 0x526774fd2a2908ad sits in the class registry
  table (index 0xf6, which the names array gives as SCREEN_FILL; doubtful).

### Lighting cb0 fill found (2026-10-10)

How it was found:
- `xpps_classes.Executable.relocations()` reads DT_SCE_RELA (95,231
  RELATIVE entries) from PT_DYNAMIC inside PT_SCE_DYNLIBDATA.
- The lighting class has a global singleton at 0xe17f90 (vtable 0xcd5c40).
  It owns the deferred-light arrays:
  - +0x330: 0xb0-byte (176) light records, the format the CS reads
  - +0x338: 0x50-byte records
  - count at +0x154, capacity at +0x158
  - up to 2,000 lights (0x7d0)
- 0x170800 is the per-frame entry. 0x16de60 â†’ 0x16ac40 is the lighting
  setup, and 0x16ad87.. writes the CS constant block (`[r13+0x108]` /
  `[r12]`).

Field sources, with the view object in r15:

| CS cb offset | Source |
| --- | --- |
| +0..8 | normalize(view+0x100) |
| +12, +16, +20 | ints: viewport size and origin |
| +24, +28 | 0 at setup, rewritten at the end |
| +32..92 | rows view+0x4b0/0x4c0/0x4d0/0x4e0, scaled by 2/width and 2/height (screen â†’ view rays) |
| +96 | 0x583eb0(view) (depth linearisation pair) |
| +104 | min(light count at 0x7d44070+0x7c0, 128) |
| +112..120 | view+0x130 âˆ’ view+0x420 (camera position minus world origin) |
| +124 | S[0xec] / S[0xf0] (0 if S[0xf0] = 0) |
| +128/132 | qword global 0x1d1df00 |
| +136 | G[0xa8] Ã— S[0xf4] (AMBIENT_BRIGHTNESS_CHARACTER) |
| +140 | G[0xa8] Ã— S[0xf8] (AMBIENT_SH_BRIGHTNESS) |
| +144..152 | sun+0x160 (direction); sun = *(0x1d1dfb8) |
| +156 | G[0xa8] |
| +160..168 | G[0xa4] Ã— sun+0x340 (sun colour) |
| +172 | 0 (ambient floor) |
| +176..208 | 9 floats at 0x5bbe0(0xe10e80)+0x44 |
| +212 | 0x5be90(0xe10e80) |
| +216 | int *(0xe10e80) |
| +220 | min(*(0xe10e80+0x104c), 128) |

Where the inputs live:
- S, the environment settings object, comes from getter 0x59d700(0x7f8e800).
  The script commands store there by their table offsets: EXPOSURE 0x2d4,
  MID_GREY 0x2dc, SKY_BRIGHTNESS 0x110/0x2d0, AMBIENT_BRIGHTNESS 0xf0,
  AMBIENT_SH_BRIGHTNESS 0xf8, DIRECTIONAL_LIGHT_BRIGHTNESS 0x104,
  AMBIENT_LIGHT_BRIGHTNESS 0x10c, HAZE_* 0x128..0x140.
- G (0xe87aa0) has no direct writers (probably a copied snapshot).
- Command table names are per-class, and offsets overlap between classes.
  Only the lighting-related names at these offsets are meaningful.

Next: G[0xa4]/G[0xa8] (likely brightness from DIRECTIONAL_LIGHT_BRIGHTNESS
and exposure), the sun object's direction and colour source (core_common
DIRECTIONAL_LIGHT / CLOCK_TIME), the sky coefficients from 0xe10e80
(0x5bbe0), and 0x1d1df00.

### The sun is a LIGHT entity (2026-10-10)

The sun:
- *(0x1d1dfb8) is the current sun. It is chosen by LIGHT methods (vtable
  0xcded20, constructor 0x26ae00, factory 0x2c5de0, class index 0x4b)
  from the directional-light list at 0x1d1dfa0: the first enabled light
  (data +0x124 == 0) whose colour luminance passes the threshold at
  0x1d1dcb0.
- Each LIGHT stores:
  - an sRGB colour at +0x310 (from data +0xa0, or an override via data
    +0xb0, helpers 0x267500/0x267540)
  - an intensity at +0x320 (data +0xd0)
  - flags at +0x324/325 (data +0x214)
  - its linear colour at +0x340 = 0x60d4c0(sRGBâ†’linear(+0x310), +0x320)
  - its direction at +0x160 (entity transform)
- `world_seaport` has 6 LIGHT_DATA objects inside the weather sections
  (0x510050 â€¦ 0x510b00, 0x5bc1b0). All are placeholders: colour âˆ’1,
  intensity 0, identity rotation. The real values therefore come from the
  weather's TIME_OF_DAY_PARAMS through the override path.

Correction to the script reading:
- The "script link" class 0x526774fd2a2908ad is TIME_OF_DAY_PARAMS (index
  0xf6 â†’ names[0xf8]).
- The {site, class, name hash} entries are therefore typed references into
  TIME_OF_DAY_PARAMS property records. They are probably serialised
  property tracks (value, u16 length, u16 kind 1/3/5/7, keyframe slots),
  not VM bytecode.
- The next decode is the TIME_OF_DAY_PARAMS reader (class 0xf6 factory and
  methods), which gives the exact record format, keyframes over
  CLOCK_TIME, and the DIRECTIONAL_LIGHT colour and direction.

TIME_OF_DAY_PARAMS (2026-10-10):
- **Classes:**
  - Runtime class 0xf6: factory 0x2cb430, object 0x410 bytes, constructor
    0x59b9c0 (sets defaults), vtable 0xd79138. This object is the settings
    object S that the lighting cb0 reads. The property handlers
    (0x59bfc0â€¦) store into it.
  - Data class 0x2f6: factory 0x2d6080, 0x70 bytes, constructor 0x59b990.
    No such objects are in the CID tables.
- **Weather entries** (unnamed class 0xe52822c9a383808f, one per weather):
  +0x30 pointer, +0x48 name, +0x50 skydome pack, +0x58 display name,
  +0x78 64-bit id. The ids:

  | Weather | Id |
  | --- | --- |
  | dismal | 50ba775c1116e1ea |
  | hdr_night | af84cc946e3c9dd3 |
  | sunset_candy | 3d2ebf7fa059d3c8 |
  | prototype_001 | dad8248f423dff22 |
  | blustery | d63d738a49531a96 |
  | early_morning | 4909139d75b53a42 |
  | hazy_sunset | 9b76bbaa7495ae15 |

  The property blocks reference these ids (block 0 â†’ dismal, block 3 â†’
  prototype). That proves the block order dismal, night, candy, prototype,
  blustery, early_morning.
- **Record layout:** the operand (4 bytes, or 8 bytes for ids/hashes)
  directly precedes the op word {u16 length, u16 kind}. The record spans
  2 Ã— length bytes from the operand start (8-aligned). Kinds seen: 0x0e and
  0x14; high words 1/2/3/5/7.
- **Not settled:**
  - Some kind-0x14 records carry an object id where the named command's
    handler takes a float (CLOCK_TIME). So the record's command and its
    operand are not always a plain "set value".
  - The applier is generic entity code (most TIME_OF_DAY_PARAMS virtual
    methods are base-entity methods in 0x276xxxâ€“0x278xxx). It has not been
    located yet. Searches for descriptor +0x28/+0x30 use only found ordinary
    vtable calls.

Link resolver (2026-10-10):
- Pack chunk dispatcher 0x30a310: ILNK â†’ 0x30a4a0, XLNK â†’ 0x30a700,
  `CID ` inline, OTYP â†’ 0x30a910, SPLP â†’ 0x30b1c0.
- **OTYP:** u32 count, then 16-byte entries {u32 site, u8 write-16-bit,
  u8 flag 0x8000, u8 kind (1 â†’ |0x1000, 2 â†’ |0x2000), u8, u64 class id}.
  The class id is resolved to its index (0x2a6e40) and written to the
  site. In `world_seaport`: 10,623 entries, mostly LO / TRANSFORM / SHAPE.
- **SPLP** (where the property links live): header {u32 n0, u32 n1, u32 n2}.
  The first table has n0 entries of 24 bytes {u32 site, u64 class id, u64
  property name hash}. For each entry:
  - site â†’ address (0x5ee750); class â†’ index (0x2a6e40)
  - descriptor = 0x4cfcb0(class index, hash): a lookup in the class's
    property table. Descriptor: +0x8 u16 type (checked against site +2),
    +0xc flags, +0x18 field offset, +0x20/+0x30/+0x40 defaults.
  - the field offset is written to site +4, and the opcode byte at site +0
    is rewritten: 0x0e/0x0f/0x10/0x14/0x15 â†’ 0x16..0x19+ variants,
    depending on flags. Defaults are copied into the payload for some
    kinds.
  - a failed lookup goes through the error path (0x5b90b0) with a code
    table at 0xaa0140.
  - two further tables follow; not decoded.
- **Conclusion:** records are VM instructions {u8 opcode, u8, u16 type,
  u32 field offset, payload}.
  - The float before a property instruction is the immediate of the
    preceding push, which is why "value before the op word" lines up for
    plain sets (EXPOSURE âˆ’12 etc.).
  - Kind 0x14 instructions also take a pushed target object (an 8-byte id
    such as the weather entry). For those, the value is pushed earlier.
  - Exact semantics need the sprig interpreter (opcodes 0x16+). The
    resolver gives the anchors: search for code switching on the
    rewritten opcode byte.

**Resolved (2026-10-10): there is no script VM.** The SPLP links serve the
data of every entity class (RECRUITER 5,435, PROXY_SITE 5,066,
LO_GROUP 1,816, â€¦, TIME_OF_DAY_PARAMS 434). They are serialised property
assignments.

Property lookup:
- 0x4cfcb0(class index, hash) binary-searches the class's own table at
  0xd057a0 + 16 Ã— index: {u32 count, u64 â†’ sorted descriptor pointers}.
- Descriptor = command record + 0x10: +0 hash, +8/+0xc kind and flags,
  +0x18 field offset, +0x20 setter, name at âˆ’0x10. Names must be resolved
  per class; the global table mixed classes.
- Each site is {u8 op, u8, u16 type, u32 offset, payload}, with the value
  directly before it. Each weather block is the list of TIME_OF_DAY_PARAMS
  field values for that weather, e.g. hazy_sunset:

  | Property | Field | Value |
  | --- | --- | --- |
  | CLOCK_TIME | +0xec | 2 |
  | AMBIENT_BRIGHTNESS | +0xf0 | 1 |
  | AMBIENT_SH_BRIGHTNESS | +0xf8 | 2.5 |
  | AMBIENT_SH_BOUNCE_SCALE | +0x100 | 1 |
  | SKY_BRIGHTNESS | +0x2d0 | 1 |
  | EXPOSURE | +0x2d4 | âˆ’12 |
  | MID_GREY | +0x2dc | âˆ’1.9 |
  | HAZE_DENSITY | +0x25c | 5.5 |

  The haze, bloom, wetness and vignette fields are listed by the tool.
- Constructor defaults: +0xec..+0xf8 = 1.0.
- `tools/xpps_script.py` lists the assignments with class-correct names
  and field offsets.

Still open:
- Three assignments carry an 8-byte prefix that is not a plain value:
  AMBIENT_BRIGHTNESS_CHARACTER (prefix = the weather-entry id),
  VIGNETTE_WIDTH and WETNESS_NOISE_PUDDLE_INTENSITY. Their value may live
  in the payload; to be checked against the op/type.
- The sun (LIGHT) and the sky coefficients are not TIME_OF_DAY_PARAMS
  fields. Their sources are traced separately.

Sun settings per weather (2026-10-10, in progress):
- **Where they are:** each weather entry's script table (entry +0x30 â†’
  {+8 â†’ list of (pointer, count)}) holds more blocks besides the
  TIME_OF_DAY_PARAMS one. 13 SPLP assignments target class LIGHT, and they
  sit exactly at those block starts (0x5119fc, 0x512cd0, 0x513728,
  0x514280, 0x514cb0, 0x5bcd30â€¦). These configure each weather's sun.
- **Values:** each is a 3-vector directly before the op word, sometimes
  with tag 0xa1 in the last slot (meaning not yet known):
  - hazy_sunset: "color" (17.0, âˆ’141.59, 0); SCALE_LOCAL (âˆ’5.0, tag)
  - other blocks: "color" (19.37, 83.0, 0); LOWER_ANGLE_FOR_WATER
    (24.72, âˆ’128, 0) and (14.86, âˆ’161, 0)
- **LIGHT property table** (class 0x4b, 96 descriptors) includes color
  (field +0x320, setter 0x2e3e50), HDR_BRIGHTNESS (0x26e9a0),
  EULER / EULER_DEGREES (0x5ab9b0 / 0x5abcb0), SCALE_LOCAL (0x5abb10),
  SHADOW_MAP_SIZE / DISTANCE / BLUR, LIGHT_WATER (+0x328),
  LOWER_ANGLE_FOR_WATER (+0x32c).
- **Inconsistency:**
  - "color"'s setter stores a single float at +0x320 (the intensity),
    then recomputes the linear colour (0x26c5a0).
  - 0x26c5a0 (the colour setter that writes +0x310) is listed under
    SHADOW_NORMAL_OFFSET_SKIN.
  - So either the per-class name association is wrong for this table, or
    these values are not plain arguments. The (x, âˆ’y, 0) shape fits angles
    (sun elevation/azimuth in degrees) better than colours.
- **Setters read (2026-10-10):**
  - 0x5abb10 (listed as SCALE_LOCAL) and 0x5abcb0 (EULER_DEGREES): vector
    Ã— Ï€/180 (constants 0xae6e34/0xae6e3c), then Euler â†’ matrix (0x600a90),
    then set the local rotation (0x5ab530). They take Euler angles in
    degrees.
  - 0x2e3e50 ("color"): stores one float at +0x320 (intensity), then
    0x26c5a0 recomputes the linear colour.
  - 0x26c5a0: colour setter; +0x310 = vector, then sRGBâ†’linear Ã—
    intensity â†’ +0x340.
  - 0x26e9a0 (HDR_BRIGHTNESS): stores +0x368.
- **Per sun (setter-identified):**

  | Light | Euler-degrees setter | Intensity setter |
  | --- | --- | --- |
  | hazy_sunset | (0, âˆ’5, tag) | 17.0 (next words âˆ’141.59, 0) |
  | another | (0, 2.5, tag) | 19.37 (83.0, 0) |
  | others | (0, 0, 7), (0, 0, 9), (0, âˆ’0.6, tag) | â€” |

  LOWER_ANGLE_FOR_WATER (plain field +0x32c): (24.72, âˆ’128, 0) and
  (14.86, âˆ’161, 0).
- **Open: the operand layout.**
  - Whether the 12 bytes before an instruction are one vector argument,
    or the argument plus extra words, is not settled.
  - (17.0, âˆ’141.59) also reads naturally as (elevation, azimuth) in
    degrees.
  - The tag 0xa1 (161) in the last slot is unexplained.
  - Static searches have not found the executor that reads the prefix and
    calls the setter.
- **Further facts (2026-10-10):**
  - The weather entries' class 0xe52822c9a383808f is index 0x2f6,
    TIME_OF_DAY_PARAMS_DATA (registry entry at eboot va 0xa692b0). Their
    +0x30 is the base entity-data "script" pointer: header +8 â†’ table of
    {pointer, count}, whose pointers are the block starts.
  - LOCAL declares local 161 (0xa1). The 0xa1 words inside prefixes are
    references to that local (the target object), so values pass through
    an operand stack.
  - Ruled out as the executor:
    - all byte-indexed jump tables in code (only 0xca2d, 0x926f77,
      0x95b1c6, 0x95f2d2 exist)
    - 0x302910 / 0x3029b0 (linked lists)
    - 0x275fc0 / 0x4cf350 (class member lists)
    - the `cmp byte ptr [rdi], 0x17` hits at 0x98b852+ (read-only data
      disassembled as code; code ends near 0x985000)
- **Emulation (2026-10-10):**
  - Neither Unicorn 2.1.4 nor icicle 0.0.11 implements AVX. Unicorn even
    runs some VEX forms natively as 2-operand SSE, silently wrong.
  - A scratch AVX layer now intercepts every VEX instruction (addresses
    indexed from the disassembly) and executes it in Python.
  - The game's own maths runs correctly with it:
    - **0x616b00 = HSV â†’ RGB** (fmodf(h, 360), 60Â° sectors).
      (17, 0.5, 1) â†’ (1, 0.642, 0.5).
    - **0x60d4c0(rgb, I) = rgb / luminance(Rec.709) Ã— max(rgb) Ã—
      2^(I âˆ’ 10)** (imports: 0x984530 = expf, 0x9847e0 = fmodf,
      0x984540 = powf). White at I = 17 â†’ 128.
  - So a LIGHT's colour is HSV (+0x310) and its intensity is in stops
    with offset 10 (+0x320). Linear colour +0x340 =
    0x60d4c0(HSVâ†’RGB(+0x310), +0x320). The constructor default is HSV
    (0, 0, 1), I = 0.
  - Consequence for the sun records: hazy_sunset's "color" prefix
    (17.0, âˆ’141.59, 0) is not an HSV colour (it gives black). Its first
    value works as an intensity (17 â†’ 128Ã—). But TIME_OF_DAY records take
    the float right before the instruction (AMBIENT_SH_BRIGHTNESS 1.25),
    and for this record that slot is 0. The operand layout per type
    (1 / 3 / 5) is still needed. The next emulation target is the spawn
    of the weather entity, to catch the executor.
- **Script executor found by emulation (2026-10-10):**
  - The weather data (TIME_OF_DAY_PARAMS_DATA hazy_sunset) was spawned
    under the emulator. Before that, CID was replicated, the game's own
    OTYP (0x30a910) and SPLP (0x30b1c0) handlers ran, and ILNK was
    applied in Python. A read watch on the script blocks caught the
    executor: **0x1b3950**, called via 0x275fc0 when the data has a script.
  - Dispatch: opcode âˆ’ 0xe through the jump table at 0x99a7e4. It was
    missed by the earlier scans because it uses `lea ecx, [rax âˆ’ 0xe]`.
  - Record layout: {u8 op, u8, u16 type, u32 field offset (patched)};
    then at align8(+0xf) a 16-byte target reference; then the **value
    expression**, evaluated by 0x1b35d0. Op 0x0e copies the result into
    target+offset (memcpy, size by type via 0x5b8ee0). Setter records
    (0x14) carry the setter pointer copied in by the loader (e.g.
    0x5abb10 Euler, 0x2e3e50 intensity). Op 0x1b is a method call through
    a pointer linked from SPLP's other tables.
  - **Consequence:** a record's value is the expression after it. For
    constants, that is the dword just before the next record's op word.
    The earlier per-weather tables, which took the dword before a record's
    own op, are shifted by one. Emulated hazy_sunset assignments:

    | Field | Value |
    | --- | --- |
    | AMBIENT_BRIGHTNESS_CHARACTER (+0xf4) | 1.0 |
    | HDR_PRELIT_OFFSET (+0x370) | 2.5 |
    | AMBIENT_SH_BRIGHTNESS (+0xf8) | 2.0 |
    | +0x250 (AMBIENT_PARTICLE_COLOR) | 1.5 |

  - Run stops at the op-0x1b record at +0x5bc59c (method pointer 0: SPLP
    tables 1/2 not linked by this harness), then at a pointer into
    unmapped memory. Next: link SPLP tables 1â€“2 (and XLNK) properly so the
    whole block executes, then read the TIME_OF_DAY_PARAMS object and the
    sun LIGHT.
- **Corrections (2026-10-10, verified by emulation):**
  1. **Property names:** a descriptor's name pointer is at **desc + 0x50**,
     not âˆ’0x10. Checked against known setters: 0x26c5a0 "color",
     0x2e3e50 "HDR_BRIGHTNESS", 0x5abb10 "EULER_DEGREES"; TIME_OF_DAY
     +0xec AMBIENT_BRIGHTNESS, +0xf0 AMBIENT_BRIGHTNESS_CHARACTER, +0x100
     AMBIENT_HDR_BRIGHTNESS. All earlier per-property names were shifted
     by one.
  2. **Values:** a plain record's value expression is at
     align8(site + 0xf) + 0x10. A setter record's (op 0x14) is at
     align8(site + 0xb) + 0x20. Vectors inside expressions are 16-byte
     aligned. Emulation of hazy_sunset confirmed AMBIENT_SH_BRIGHTNESS
     +0xf8 = 2.0.
  - `tools/xpps_script.py` applies both rules.
  - **hazy_sunset, corrected:**

    | Property | Value |
    | --- | --- |
    | CLOCK_TIME | 1700 |
    | AMBIENT_BRIGHTNESS (+0xec) | 1 |
    | AMBIENT_BRIGHTNESS_CHARACTER (+0xf0) | 1 |
    | +0xf4 | 1 |
    | +0xf8 | 2 |
    | AMBIENT_HDR_BRIGHTNESS (+0x100) | 13.35 |
    | EXPOSURE (+0x2d0) | âˆ’12 |
    | EXPOSURE_ADAPT | 1 |
    | MID_GREY | âˆ’1.9 |
    | EXPOSURE_ADAPT_MIN / MAX / SPEED | âˆ’1 / 3.5 / 4 |
    | HAZE_DENSITY | 5.5 |
    | HAZE_FROM_SUN_COLOR | (0.8, 0.85, 1) |
    | bloom 0.7 / 0.2 / 0.08 | â€” |
    | vignette 0.55 / 0.65 / 0.54 | â€” |
    | FX_HDR_BRIGHTNESS_OFFSET | âˆ’5 |

- **Sun per weather** (LIGHT assignments in each weather's script blocks;
  directions and colours computed by running the game's own setters
  0x5abb10 and 0x2e3e50 under emulation):

  | Weather | Clock | EULER_DEGREES | HDR_BRIGHTNESS (stops) | Direction +0x160 | Linear colour |
  | --- | --- | --- | --- | --- | --- |
  | dismal | 1700 | (0, 35, âˆ’175.67) | 7 | (âˆ’0.405, âˆ’0.869, âˆ’0.284) | 0.125 |
  | hdr_night | 0000 | â€” | â€” | â€” | â€” |
  | sunset_candy | 1710 | (0, 19.37, 83) | 12 | (0.947, 0.263, âˆ’0.182) | 4.0 |
  | prototype | 1000 | (0, 39.37, 25) | â€” | (0.902, 0.173, âˆ’0.395) | â€” |
  | blustery | 1800 | (0, 24.72, âˆ’128) | 9 | (0.034, âˆ’0.912, âˆ’0.408) | 0.5 |
  | early_morning | 0600 | (0, 14.86, âˆ’161) | â€” | (0.331, âˆ’0.889, âˆ’0.316) | â€” |
  | hazy_sunset | 1700 | (0, 17, âˆ’141.59) | 12 | (0.320, âˆ’0.878, âˆ’0.355) | 4.0 |

  - Colour stays the default HSV (0, 0, 1), i.e. white, unless set; no
    weather sets "color".
  - Rows +0x170/+0x180 hold the rest of the rotation.
- **Still open:**
  - Method calls in the blocks (one 0-argument call, then 3â€“6 three-argument
    calls per weather, probably the ambient-light list) need call adapters.
    The stub builder 0x30bc00 â†’ 0x4cf650 looks them up in a registry that
    is not filled by the 168 static constructors (all run fine under
    emulation). Only 11 of 3,525 method links resolve.
  - G[0xa4] / G[0xa8] and the sky coefficients are still untraced.
- **Full weather spawn under emulation (2026-10-10):** all seven
  TIME_OF_DAY_PARAMS_DATA entries spawn to completion through the game's
  own pack linker (OTYP 0x30a910, SPLP 0x30b1c0), spawn (0x2768d0),
  script executor (0x1b3950) and setters.
  - **Method calls:** the executor calls `[r14+8]`, the call adapter.
    Adapters are the method descriptor's +0x10 thunk:
    - RESET_AMBIENT_LIGHTS â†’ 0x1b840 â†’ 0x59c030: count +0x230 = 0
    - ADD_AMBIENT_LIGHT â†’ 0x21fc0 â†’ 0x59c050(obj, HSV vec4, dir vec4,
      int type), max 6 lights, stored at obj+0x110+0x30Â·i as {RGB =
      HSVâ†’RGB, normalised direction, type}
  - Linking adapters through 0x30bc00/0x4cf650 still fails under
    emulation (11 of 3,525). The harness supplies the thunk at call time;
    the arguments and the call are the game's own.
  - **Harness support:**
    - thread-local allocator: fs:[0] = TLS block, TLS slot from
      0xd9e058 â†’ allocator whose vtable[0] allocates
    - memcpy/memset/expf/fmodf/powf imports
    - AVX layer trapping every VEX instruction via UD2
  - Results (settings +0xec..+0x100 order: AMBIENT_BRIGHTNESS,
    _CHARACTER, +0xf4, +0xf8, +0xfc, AMBIENT_HDR_BRIGHTNESS; then
    EXPOSURE, MID_GREY):

    | Weather | +0xec..+0x100 | EXPOSURE | MID_GREY | Lights |
    | --- | --- | --- | --- | --- |
    | dismal | 1, 1, 1.25, 2.5, 1, 6.5 | âˆ’8.6 | âˆ’1 | 6 |
    | hdr_night | 1, 1, 4, 3, 1, 4 | âˆ’6 | âˆ’3 | 2 |
    | sunset_candy | 1, 1, 1, 2, 1, 13.35 | âˆ’11.75 | âˆ’2.2 | 2 |
    | prototype_001 | 1, 1, 1, 2.5, 1, 15.5 | âˆ’15 | âˆ’1 | 6 |
    | blustery | 0.4, 1, 1.25, 1.65, 1, 9 | âˆ’8 | âˆ’1.25 | 6 |
    | early_morning | 1, 1, 0.8, 1.5, 1, 4 | âˆ’8.4 | âˆ’1.5 | 3 |
    | hazy_sunset | 1, 1, 1, 2, 1, 13.35 | âˆ’12 | âˆ’1.9 | 4 |

    Example ambient-light lists:
    - hazy_sunset: (0.253, 0.271, 0.324) up, type 1; (0.08, 0.087, 0.1)
      âˆ’X; (0.1, 0.088, 0.08) +Y; (0.2, 0.2, 0.2) down, type 1
    - early_morning: (1, 0.367, 0) towards (âˆ’0.507, 0.507, 0.696),
      type 1; (0.8, 0.967, 1); (0.4, 0.9, 1) +X, type 1

    The full lists for every weather come from the harness, scratch
    script `emu_spawn2.py`.
  - **Settings-changed path (0x26fe10, 3.6 KB):** it now runs to
    completion under emulation (needed F16C vcvtps2ph/vcvtph2ps). The
    settings singleton *(0x7f8e800) points at the spawned TIME_OF_DAY
    object.
  - **Correction, cb0 +176..+208 is not nine coefficients:**
    - 0xe10e80 is the sky manager. 0x5bbe0 returns its active sky object,
      or lazily creates a 0x68-byte placeholder through 0x449e60.
    - The arguments to 0x449e60 look like width 1, height 1, one mip and
      a format word 0x2edbe6ff, i.e. a 1Ã—1 texture.
    - Its +0x44..+0x63 are an 8-dword resource descriptor (a T#) and
      +0x64 is one dword. The lighting CS loads cb0+176 as dwordx8, the
      way a texture descriptor is loaded.
    - So cb0 +176..+208 is the sky texture binding: a 1Ã—1 fallback until a
      sky FX object installs the real one (0x5bcf0 / 0x5bd20; callers
      0x46d800â€“0x46dc30 and 0x44f5b0).
    - +212 = 0x5be90(manager), +216 = *(0xe10e80), +220 = min(count at
      +0x104c, 128). All are zero with no sky registered.
  - The SKYBOX_DATA of skydome_hazy_sunset (0x729b40) spawns under
    emulation, but nothing registers with the manager at spawn. The real
    sky object probably comes from the pack's FX_SKY_META / unnamed render
    classes on activation or the first frame.
  - **Sky resource found (2026-10-10). This revises the point above:
    cb0 +176..+208 ARE nine floats.**
    - The installer is class SKYBOX (index 0x4c; constructor 0x46d5f0,
      factory 0x2c5e60, vtable 0xd69d38 + 0x10). Its method 0x46d800 takes
      the SKYBOX_DATA (entity +0x28) and looks up three resources by id
      in the resource registry (0x44a510 on 0x7d4bea8):
      - data +0xa0 â†’ sky manager 0xe10e80 (0x5bcf0)
      - data +0xa8 â†’ global 0xe86e40
      - data +0xb0 â†’ global 0xe86e50 (âˆ’1 = none in the city skies)
    - The +0xa0 resource is an object of core class 0xce49e3bdff346c03 in
      the skydome pack: a cube-texture resource. It has a T# at +0x00..+0x1f,
      id at +0x28, flags at +0x30, then **9 floats at +0x34..+0x57**. The
      runtime object is pack object âˆ’ 0x10, so the cb0 fill's obj+0x44..+0x64
      are exactly these floats. They are evaluated in the lighting CS as 8
      products plus a constant (an L2-SH style sky term).
    - The 1Ã—1 placeholder that 0x5bbe0 creates when no sky is registered is
      the same class, with zeros.
    - The +0xa8 resource is an ordinary texture descriptor (ee8b65de):
      the sky texture held at 0xe86e40.
    - Per weather: skybox pack, sky resource id, and the nine coefficients.

      | Weather | Pack | Sky id | Coefficients |
      | --- | --- | --- | --- |
      | dismal | skydome_dismal | 687ef8dbâ€¦ | 0.0152, 0.0045, 0.0345, 0.0404, âˆ’0.0006, 0.0019, 0.0006, 0.0041, 0.0054 |
      | hdr_night | skybox_hdr_night | 687ef8dbâ€¦ | 0.0001, âˆ’0.0002, 0.0023, 0.0032, âˆ’0.0013, âˆ’0.0003, âˆ’0.0006, 0.0007, 0.0008 |
      | sunset_candy | sky_sunset_candy | 687ef8dbâ€¦ | 0.0178, 0.0272, 0.5375, 0.5483, 0.007, âˆ’0.0003, 0.055, 0.0012, 0.0152 |
      | prototype_001 | skybox_prototype_001 | 687ef8dbâ€¦ | 1.1012, 0.9306, 6.67, 6.1958, 0.5912, 1.0684, 2.2788, 1.5468, 0.8204 |
      | blustery | skydome_blustery | 687ef8dbâ€¦ | 0.006, 0.0045, 0.0563, 0.0562, 0.0002, 0.0013, 0.0071, 0.0015, 0.0013 |
      | early_morning | skydome_early_morning | 9f3957efâ€¦ | 0.0125, 0.0051, 0.0217, 0.0361, 0.0074, 0.0008, âˆ’0.0078, 0.0018, 0.0028 |
      | hazy_sunset | skydome_hazy_sunset | 687ef8dbâ€¦ | 0.1103, 0.057, 0.1473, 0.1966, 0.0165, 0.0222, âˆ’0.0043, 0.0329, 0.0099 |

  - **Next:**
    - cb0 +212/+216/+220 come from the same manager (0x5be90, *(0xe10e80),
      count at +0x104c): read them with the real sky installed (call
      0x46d800 on the spawned SKYBOX under emulation);
    - trace G[0xa4] / G[0xa8].
### Lighting pass wired into the runtime (2026-10-10, placeholders)

Code:
- `build_shader_cache.py --lighting` emits shaders/lighting.* (object id
  0xc7cc8f984a9b099d, 16Ã—16 threads).
- `GameShaderRenderer::RunLighting` binds the G-buffer and depth
  (now R32_TYPELESS with an SRV) and dispatches.
- main.cpp builds cb0 from the decoded layout:
  - position rows from the inverse view-projection, folded with
    pixel â†’ NDC and viewer â†’ tile space;
  - camera position and forward;
  - weather values from %LOCALAPPDATA%\InfamousNative\weather\<w>.txt,
    generated locally and never in the repo.
- Views 5â€“7 show the outputs. G cycles views; `[`/`]` set display stops.

Placeholders (labelled in code and window title):
- G[0xa4] / G[0xa8] = 1
- cb +96/+100 depth pair; +128/+132 = (0, 1); +212..+220 = 0
- no lights
- T#1 flags black; T#8 black; T#19/T#20 white; T#6/T#7 white; T#14
  (1, 0); probe arrays black
- display tone map: x/(1+x)

Translator fixes found on the way:
1. Forward `s_cbranch_execz` that leaves a loop (target past the back
   edge) is now kept as a per-lane exit. Before, the lighting CS's three
   tile loops spun to the 65,536 cap and nothing was stored.
2. Packed (compr) colour exports decode by SPI_SHADER_COL_FORMAT
   (UNORM16 / SNORM16 / UINT16 / SINT16 / FP16). MRT1 (normals) is
   UNORM16 and was decoded as half-float (NaN / 65408). PsInfo gained
   col_format (word 3 after the PS code pointer).
   - Checks: 22/31 compute and 60/60 c31 pixel shaders still compile;
     c31's 190 shaders regenerated.
3. `s_and_saveexec` with sdst == ssrc: fixed (the source is read into a
   temporary before sdst takes the old exec).

**Zero lighting found (2026-10-10, later):** the lit term is
`T#8 + ambient + T#4.x Â· T#4.w-term Â· Î£ light`, and T#4.x = MRT2.x = the
world PS's `attr0.w` (or `attr1.w`) = `abs(vertex stream 1)`, a 16-bit
float stream interleaved at +6 into the 8-byte position records (378 of
400 c31 records). Its raw SRV started at a 4-byte but not 16-byte boundary.
D3D11 requires raw views to be 16-byte aligned
(D3D11_RAW_UAV_SRV_BYTE_ALIGNMENT), so creation failed and the null view
read as zeros. `PackRange` now copies such ranges into their own buffer.
Result on c31: MRT2.x is set on every geometry pixel, MRT1 is complete, the
814 NaN samples in MRT4 (probe views, same cause) are gone, and the lighting
pass outputs light on ~50% of geometry samples.
**Ghidra decompile of the cb0 fill 0x16ac40 (2026-10-10).** Ghidra 12.1
runs headless on a plain ELF rebuilt from the fSELF (LOAD segments,
RELATIVE relocations applied). It settles the inputs:
- cb+96/100 = 0x583eb0(view) = (1/far, (far âˆ’ near)/(nearÂ·far)), with
  near/far at view +0x584/+0x588 (constant at 0xae44e0 = 1.0). Then
  1/z = dÂ·(fâˆ’n)/(nf) + 1/f, i.e. the game's depth is **reversed-Z**: sky = 0,
  which the CS skips. The game-shader path now renders reversed-Z (clear
  0, GREATER) and passes this pair in tile cm.
- G = static render-tuning block, initialised once by 0x1bc430:
  G[0xa4] = G[0xa8] = G[0xac] = 1.0, with no other writers. The former
  "placeholder 1" is the game's value.
- cb+212 = G[0xa8]Â·S[0x250]; cb+216 = int *(0xe10e80); cb+220 =
  min(*(0xe11ecc), 128); cb+104 = min(*(0x7d44830), 128); cb+0xe0+16Â·k =
  splat(obj+0xe0) for each object in the list at 0x7d45038 (k = obj+0xfc).
- 0xe10e80+0x10 is a lazily made 0x68-byte texture object
  (0x449e60: type 0x1f7â†’0x1f8, T# at +0x18, a 9-float clear value at
  +0x44: (0,0,0,1e-10,0â€¦)). cb+176..208 copies that clear value.
- Lighting resources (FUN_00016d10 = textures, 00016b70 = buffers, 00016eb0
  = UAVs). R[i] = render-target set *(0xe682a8)[i]; surface j's T# is at
  +0xb4 + jÂ·0xd0:
  - T#0 = R[2] surface idx (idx = R[2]+0x784), the depth
  - **T#1 = the next T# of the same surface (+0xd4): the stencil**
  - T#2..5 = R[0] surfaces 0, 1, 2, 4 (MRT0/1/2/4)
  - T#6 = 0x26fae0(settings 0x1d1ebf0)
  - T#7 = the 0xe10e80 texture
  - **T#8 = R[2] colour 0** (the target the depth belongs to; written by an
    earlier pass)
  - T#11/12 buffers 0xe11ed4 / 0xe11ec4; T#13 0xe11e98; T#14 = texture at
    *(0x7d4c378)+0x18 (BRDF LUT); T#15 buffer 0x7d44828; T#16..18 = three T#s
    at 0x7d447a0/c8/f0 (cascades); T#19 = R[9] colour 0; T#20 = R[10]
    colour 0; buffers 9/10 = lights (0xb0) and 0x50-byte records; UAVs
    0..2 = lighting +0x120/+0x130/+0x140.
- Frame order (0x191100): if a sun exists and G[0xa4] â‰  0, the cascaded
  shadow manager 0x7d45120 (0x43b740/0x43c490) renders into R[9] (= T#19,
  sun shadow mask); then 0x16de60 runs the lighting.

**Grey/dark lit output resolved (2026-10-10).**
- The grey albedo came from the test harness: the runtime was started from
  `runtime\x64\Release`, so `data\texture_index.csv` (a relative path)
  wasn't found, and every material texture fell back to white. Started from
  `native-pc\`, MRT0 holds the real colours.
- The lit targets kept earlier frames' pixels (the CS writes only depth â‰  0).
  They are now cleared before each dispatch.
- The local weather files had `sun_color` 2â»Â¹â° (intensity 0) for every
  weather. They now use the emulated 2^(HDR_BRIGHTNESS âˆ’ 10): dismal 0.125,
  blustery 0.5, sunset_candy / hazy_sunset 4.0. prototype, early_morning and
  hdr_night set no HDR_BRIGHTNESS in the decoded records (their sun
  presumably comes from the undecoded method calls).
- CS sun term (lines decoded from the translated shader):
  - h = normalize(âˆ’sun âˆ’ V); NdotL = saturate(âˆ’NÂ·sun) Ã— T#19 (shadow)
  - diffuse = albedo Â· (1 âˆ’ F) Â· (NdotL + 0.5Â·[stencil bit 2]Â·saturate(NÂ·sun))
    (back-light/translucency)
  - plus GGX-style specular, all Ã— sun colour
  - uav1 = diffuse + ambient; uav2 = uav1 + T#8 + T#4.x-scaled specular
- With blustery's sun 0.5 the output peaks near 0.05 (albedo 0.3 Ã— 0.5 Ã—
  NdotL). That is consistent; the game's exposure/tone map (EXPOSURE etc.)
  is applied in a later pass that isn't ported yet.
- ~~Open: alpha-tested foliage disappears with real textures~~ **fixed
  (2026-10-10)**, see "Foliage alpha test" below.

### Exposure and tone map (2026-10-10)

Frame order (0x1929c0): adaptation 0x192df0 (which meters via 0x171610),
then the final post pass 0x1a67d0 into the back buffer.

**Exposure.** The post object lives at 0xe682b0; its +0x17260 (0xe7f510) is
the base exposure and +0x17264 (0xe7f514) the adapted one. Settings come from
TIME_OF_DAY_PARAMS: +0x2d0 EXPOSURE, +0x2d4 EXPOSURE_ADAPT, +0x2d8 MID_GREY,
+0x2dc/+0x2e0 ADAPT_MIN/MAX, +0x2e4 ADAPT_SPEED.
- base = 2^(EXPOSURE + 10 + G[0x1b8]), with G[0x1b8] = 0 (0x195370; exp2 is
  thunk 0x984566).
- Metering (0x1713e0, compute shader id 0x14cf3daeccae246b, 32Ã—18 threads,
  one group per 128Ã—72 tile). cb: luminance weights (0.3086, 0.6094, 0.082)
  at 0x998000, the same Ã— base, w/h, (1/w, 1/h), 17280/(w, h),
  2073600/(wÂ·h), tiles x. Per pixel it computes
  ln(max(1e-4, wÂ·T#1 + wÂ·baseÂ·T#0)) with a radial weight (in doubles),
  reduces each tile in LDS and stores one float.
- 0x171610: the CPU sums the tiles of the previous buffer of the pair
  (skipping the first two frames); mean = exp(Î£), a weighted geometric mean.
- 0x192df0: a ring of 10 means (capacity set by 0x18ddd0) â†’ average. After
  a two-frame warm-up that resets the ring:
  target = clamp(0.17Â·2^MID_GREY / average, 2^MIN, 2^MAX);
  E += SPEEDÂ·dtÂ·(count/10)Â·(targetÂ·base âˆ’ E).
  With EXPOSURE_ADAPT = 0, E = base.
- Per weather, written by `tools/weather_exposure.py` into the local weather
  files:

  | Weather | EXPOSURE | MID_GREY | MIN / MAX | SPEED |
  | --- | --- | --- | --- | --- |
  | dismal | âˆ’8.6 | âˆ’1 | âˆ’0.6 / 1.5 | 4 |
  | hdr_night | âˆ’6 | âˆ’3 | âˆ’3 / 2.4 | 4 |
  | sunset_candy | âˆ’11.75 | âˆ’2.2 | âˆ’1 / 2.5 | 4 |
  | prototype | âˆ’15 | âˆ’1 | âˆ’1 / 3 | 4 |
  | blustery | âˆ’8 | âˆ’1.25 | âˆ’1.4 / 1.4 | 5 |
  | early_morning | âˆ’8.4 | âˆ’1.5 | âˆ’1 / 2.7 | 5 |
  | hazy_sunset | âˆ’12 | âˆ’1.9 | âˆ’1 / 3.5 | 4 |

  All have ADAPT = 1.

**Post shader.** The first SHADER object of all_shaders.xpps (section 0, 16
VS/PS passes). Its program constructor is 0x1a6580: it resolves parameter
name hashes against the object's table at +0xd40, entries {u64 hash, u64
info}; the info carries the cb12 dword offset or the T# slot. Pass 1 is the
default variant (table 0x7d4c050[1]).

| cb12 dword | Value (0x1a67d0) | Default |
| --- | --- | --- |
| 0 | adapted exposure E | â€” |
| 1 | pivot = 0.17Â·2^G[0x1b4] | 0.0300 |
| 2, 3 | G[0x1ac], pivot^(1âˆ’G[0x1ac]) | 1, 1 |
| 4, 5 | G[0x1b0], pivot^(1âˆ’G[0x1b0]) | 1, 1 |
| 6 | G[0x1bc] (saturation lerp) | 0 |
| 7 | 1 âˆ’ *(0xda085c) (luminance floor) | 0.01 |
| 8 | *(0xda0858) (distortion) | 0.02 |
| 10 | second-LUT weight (grade volumes 0xe870a0) | 0 |
| 12..15 | LUT (wâˆ’1)/w, 0.5/w (Ã—2) | 0.75, 0.125 |
| 16..19 | 2Â·G[0x1a0], 2Â·G[0x1a4], âˆ“1/max(1e-4, G[0x1a8]) (vignette) | 0, 0, âˆ’1e4, 1e4 |

Textures:
- T#8 = R[2] colour 0 (the HDR scene the lighting writes)
- T#9 = 0xe70a9c's T# (bloom chain)
- T#10 = 0xe78410 (distortion)
- T#11 = *(0x7d4c368) (dither noise)
- T#12/13 = colour-grade LUTs (0xe86e50/58)
- T#14 = the depth's stencil

PS (pass 1): c = T#9 + EÂ·T#8(uv + T#10Â·cb8). Then:
- saturation lerp and floor on Rec.709 luminance
- a two-segment power curve around the pivot (identity by default)
- vignette
- a rational filmic curve, saturated
- LUT T#12, lerped toward T#13 by cb10 where stencil bit 0 is clear
- Â±0.5/255 dither

**LUTs.** The default (0x1956d0) is a 4Ã—4Ã—4 RGBA8 identity (bytes at
0x999550). SKYBOX_DATA (skydome packs; record = CID offset âˆ’ 0x10) holds
+0xa0, the environment texture (â†’ 0xe10e80 = lighting T#7), +0xa8 (â†’
0xe86e40) and +0xb0, the grade LUT (â†’ 0xe86e50, 0x46d800). Only
early_morning sets one (ac22c518e2f26257); the others leave âˆ’1, i.e.
identity.

**Translator.** It gained f64 ops (cvt, mul, fma, rcp via float) and
`PsInfo.volumes`. MIMG instructions don't encode the address count, so
textures the engine binds as 3D are named by descriptor key.
`build_shader_cache.py --lighting` now also builds `luminance` and
`tonemap_{vs,ps}`.

**Runtime.** `GameShaderRenderer::UpdateExposure` and `DrawTonemap`
present view 5 through the game's pass. On c31 (blustery) E adapts from 4 to
10.5 = baseÂ·2^MAX within about a second; the frame is mostly empty sky, so
the measured mean is tiny.

Placeholders in the post pass:
- bloom (T#9 black)
- dither (mid-grey, i.e. none)
- metering T#1 (black)
- early_morning's LUT (identity)

### The sky (2026-10-10)

The sky is drawn by 0x46ca80 (program constructor 0x46c990): for each sky
object, bind its material (0x448640 textures/samplers, 0x450460 material
parameters), fill the engine block, and draw a full-screen quad (0x4489a0).
The quad goes into the HDR scene target (R[2] colour 0) at the far plane,
before lighting. This is lighting's T#8: geometry pixels get overwritten by
the lighting CS, sky pixels keep the sky.

**Packs.** Per weather (SKYBOX_DATA packs): skydome_{blustery,dismal,
hazy_sunset,early_morning}, sky_sunset_candy, skybox_{hdr_night,
prototype_001}.
- blustery, dismal, sunset_candy: a full-screen sky shader (type-11
  section).
  - Its material is the type-4 section: +0x20 shader object, +0x28 data
    block (cb V#, then T#s, S#s, parameter values), +0x30/+0x38 textures.
  - Shader object header: +0x2c T# count, +0x30 S# count, +0x34
    constant dwords, +0x38 parameter dwords, +0x40/+0x44 parameter kinds
    (here 0xb, 0xc, 0xd; dwords per kind from 0xaeadc0), +0xb0 parameter
    table, +0xc0 declared samplers ({hash, S# slot, S# words}).
- Correction: every weather uses the full-screen sky. The sky shader is
  the one whose parameter table has the view-ray hash b819d74fâ€¦, and its
  material is any record pointing at it from +0x20. Type-4 sections hold
  several materials (hazy_sunset +0x1a0); hdr_night's is in a type-0
  section. All seven weathers render.
- The 80â€“178 triangle draw records in hazy_sunset, prototype, early_morning
  and hdr_night are separate distant-backdrop meshes (about 5 km wide) with
  G-buffer materials. Not drawn yet.

**Shader.** Pass 0 is the on-screen sky. Pass 1 is the probe/reflection
bake variant: it applies DESAT_SKY_FOR_BAKE (S[0x374]).
- VS: quad position at z = 0 (reversed-Z far); param0 = view ray, param1 =
  ray in the sun basis.
- PS (blustery):
  - T#8 is a 4096Ã—512 BC6 sky panorama, sampled at (azimuth, elevation) of
    the ray.
  - T#12 is a 256Ã—128 BC1 mask, T#10/11 are BC6 cloud layers through planar
    UV transforms.
  - A gradient is lerped by 0.5Â·param1.x + 0.5 (the sun side vs the
    anti-sun side).
  - Output Ã— brightness.
- dismal/candy add a sun/moon disc texture (border-clamped sampler).

**Engine block (cb12)**, placed by parameter hash:

| Hash | Contents |
| --- | --- |
| b819d74fâ€¦ | view rays: far-plane unprojection rows (x, y, w) in tile space |
| 36b97a86â€¦ | transpose(AÂ·B). B = [v, zÃ—v, z] with v = âˆ’normalize(sun.xy) (0x600d90; no sun â†’ (1, 0.5)). A = 0x600b90(yaw âˆ’k[1], pitch k[2]) from parameter kind 0xb |
| 9f239beaâ€¦ | sun-disc scale 0.5/tan(0.5Â·k[0]); k[0] = angular size (blustery 1Â°, dismal 2.7Â°); the import 0x984516 is taken to be tanf |
| 55e5cc96â€¦ | brightness G[0xac] = 1 |
| a85641e1â€¦5e / â€¦5f | cloud UV transforms (parameter kinds 0xc/0xd, 0x450460) from (scale s, scroll u, v, rotation w): rows sÂ·R(tÂ·w)â‚€, âˆ’sÂ·Râ‚, (0.5 + tÂ·u, 0.5 + tÂ·v), with t the game clock (+0x1a4) |
| 6331a3dcâ€¦, 26ee377dâ€¦ | G[0xb0..0xc0] = 0 |
| 860c2386â€¦ | S[0x374] (bake pass only) |

**Material block (cb13):** the material's constant-buffer V# (60 floats
for blustery).

**Tooling and runtime.**
- `build_shader_cache.py --lighting` also writes
  `packs/sky_<weather>.sky`: shader hashes, textures, samplers, material
  constants, parameter kinds and values, parameter table.
- `GameShaderRenderer::LoadSky` / `DrawSky` draw it.
- GCN S#s map to D3D11 samplers (`GcnSampler`).
- BC6H textures load (dfmt 40).

**Exposure** now meters a real frame: blustery's average luminance is 0.12,
E â‰ˆ 2.4.

**Fixed:** the probe pack names are sh-world_seaport(candy) and (night)
for sunset_candy and hdr_night; the runtime looked for the weather name
and failed with a dialog.

### Bloom (2026-10-10)

**Programs.** Program table 0x44b170 â†’ 0x7d4bea8 + 4Â·idx; shader objects in
all_shaders by id (+0x18), each used at pass 0:

| Pass | Section | Id | Slot | Code |
| --- | --- | --- | --- | --- |
| bright | 0x176d0 | a963f4cb205feea6 | 0x7d4c010 (pass bb038ebaâ€¦; variants af46â€¦ / f589â€¦ are other modes) | 0x193e30 â†’ 0x1a8830 |
| copy (2:1) | 0x6970 | 188b99e4b8e919af | 0x7d4bed0 | 0x455f00 |
| blur | 0x252d0 | 637d5699fc51 | 0x7d4bf98 | 0x191ac0 / 0x1a78f0 |
| combine | 0x23ff0 | 8f46e276d4f52d86 | 0x7d4bfa0 | 0x1a7d60 |

- The VS (user SGPRs 4â€“7) and the PS (cb12) share one engine block.
- Parameters go by the object table (+0xb0); textures are parameter table
  +0xd0, samplers +0xc0.
- Some fetches read the block through a V# in the descriptor table at the
  cb usage location, so the V# must be filled.

**Chain (0x192050).** Levels at 0xe70a9c, 0xe72140, 0xe73058, 0xe73f70,
0xe74e88; each has a blur partner at +0x78c.
- Level 0 is Â¼ resolution (inferred), each further level halves.
- Bright pass:
  - scene T#8 and depth T#9; depth goes through an EQUAL compare sampler,
    so sky vs. geometry selects a threshold row;
  - 4 taps at Â±Â¼ target texel;
  - per channel t = max(0, c âˆ’ threshold), out = scaleÂ·tÂ²/(toe + t), averaged;
  - rows lerp from a = (EÂ·SCALE, THRESHOLD/E, TOE/E, 0) to
    b = (EÂ·SCALE_SKY, THRESHOLD_SKY/E, TOE_SKY/E, 1) at k/4.
  - The settings are TIME_OF_DAY +0x2f4..0x308, copied to G+0x17c..0x190 by
    0x1b8e60 (`tools/weather_exposure.py` writes a `bloom` line).
- Each level: 7-tap blur, horizontal then vertical, offsets (âˆ’5.243,
  âˆ’3.3267, âˆ’1.4231, 0.4742, 2.3737, 4.283, 6.0)/size, weights 0.0182 â€¦
  0.0044. Then a copy into the next level.
- Combine: bicubic/bilinear upsampling of levels 1â€“4 with their sizes,
  weights S+0x310 = 1 (TIME_OF_DAY default), alpha = strength S[0x30c] = 1,
  into level 0 = the tone map's T#9.

**Runtime:** `RunBloom`, the generic `DrawPost`, and compare samplers in
`GcnSampler`.

### Foliage alpha test (2026-10-10)

The foliage pixel shaders (5c07â€¦, 7a50â€¦, 6187â€¦, c61fâ€¦) are the game's own
alpha test, e.g. 5c07 (material 0x456430, VS 33f5â€¦):
- kill if attr2.z Â· tex1.x + attr2.w < 0, where attr2.zw = instance record
  +164/+168 (0 in our instance record: passes);
- needle UV = vertex stream sem6 (16_16 float) + instance +172/+176;
- kill if the needle atlas alpha (BC3, core_common) < material cb +8.

Every foliage pixel was killed because the UV read 0. Cause: **D3D11 links
VS outputs to PS inputs by register, not by semantic name.** The PS skips
TEXCOORD1, so its TEXCOORD2 got register 2 = the VS's TEXCOORD1 (constant
0). `gcn_to_hlsl.py` now declares every TEXCOORD index up to the highest
used one on both sides (unused gaps as `*_gapN` fillers), so the registers
line up. This affected every shader pair with a gap in its interface, not
just foliage. Pine needles and shrubs now render in c31.

### Sun shadow mask, T#19 (2026-10-10, in progress)

**Frame (0x191100).** If a sun exists and G[0xa4] â‰  0: 0x43b740 says whether
shadows are on; R[9] (= T#19) is bound by 0x3012b0 and cleared when they
are off. Then 0x43c490(manager 0x7d45120, view, 1) loops the cascades
(stride 0x8e0, count +0x2380); for each active cascade (+0x8d8 set, +0xd):
- 0x439ab0: bind the cascade's depth target (+0x120), viewport from the
  cascade's bounds;
- 0x198bc0(+0x8d8, ctx, 0x27, 0x28): draw the casters with material passes
  0x27/0x28 (the shadow-depth passes);
- 0x439c90: unbind;
- 0x43c600: bind R[9] and draw the screen-space resolve for that cascade.

**Per-frame setup (0x43b7b0, from 0x41b490).**
- Cascade count = quality table 0xda08c4[qÂ·0x14] (0 at q 0) + 4
  (0xdf9d24) = 4 slots. Map size 2048 (0xdf9d2c / 0xdf9d38).
- Cascade 0 is a special mode, only used when the camera's +0x658 object has
  +0x2f4 set (then 0x43aab0 / 0x43b2e0 with 410/fov); otherwise it is
  released and cascades 1â€“3 are live.
- Sun transform = sun entity +0x160..+0x19f; shadow distance = sun +0x368
  (0x26ea10; default 20000).
- Split distances: manager +0x240c (count +0x2414), scaled by
  0.9/fov-factor (camera +0x598 clamped to 0.35/0.9/1.1/1.5);
  0x583e20 / 0x583e80 convert view distance â†” the reversed depth.
- 0x439080 fits each cascade: 0x441080 (general fit: bounds, texel
  snapping, caster cull; ~1100 lines), 0x442500 when cascade +0xc > 0,
  0x440530 for the special mode. Result: view +0x430..+0x46f = shadow
  projection, +0x4b0.. = its inverse, +0x420 = origin (tile space),
  +0x7b0/+0x7b8 = bounds; +0x750..+0x78f = projection Ã— NDCâ†’texture
  (xÂ·0.5+0.5, âˆ’yÂ·0.5+0.5, z, 1).

**Resolve program** = all_shaders object `f090e8019f3d6a5e` (8 VS/PS
passes, pass ids at object +0x120 + 0xb8Â·i), loaded by 0x44b170 into slots
0x7d4bea8 + 4Â·(0xb2..0xbe):
| pass | slot | used for |
| --- | --- | --- |
| 3 `b3a1ed9dâ€¦` | 0xb8 | generic cascade (0xd9df30 + 0x2e0) |
| 4 `4f1a648dâ€¦` | 0xba | last cascade (+0x2e8) |
| 5 `82441909â€¦` | 0xbc | cascade 1 when cascade 0 is live (0x19e110) |
| 6 `8166a963â€¦` | 0xbe | cascade 0 volume (0x19e300, frustum box) |
0x19e110 = full-screen draw with depth bounds; 0x19e300 = the cascade's
frustum box with depth bounds.

Pass 3 PS (`ff7c7724â€¦`): T#10 = MRT1 normal (octahedral .zw), T#9 =
stencil (bit 2 â†’ back-light, normal offset sign), T#8 = depth, T#0 = the
cascade depth map through compare sampler s8. Position = view ray (VS attr1)
Ã— depth; normal offset; Ã— cb6 +128 (cascade matrix); 16-tap weighted PCF
(s36 = map size, s37 = 1/size); fades from cb6 +192.., +400.., +416; cb5
+80 = sun direction. Output = shadow term in R[9].x.

**cb6 (0x330 bytes, 0x43e3e0, bit-selected fields).** +0x00 viewâ†’shadow
(composite, bit 1); +0x40 Ã— 0x11d240 (bit 2); +0x80 shadow-texture matrix
relative to the camera (bit 4); +0xc0 depth range (1/(fâˆ’n'), âˆ’n'/(fâˆ’n'))
(bit 8); +0xc8 fade (bit 0x10); +0xd0 (range Â± size/2, âˆ’1/size, 1/size)
(bit 0x80); +0xe0 (1, (farâˆ’near)/near); +0xe8 (0.0005, 0.01); +0xf0 /
+0x130 cascade-0 matrices; +0x170 bounds scale/offset (bit 0x1000);
+0x180 cascade-0 selection; +0x188 depth pair; +0x190 size; +0x194 1/size;
+0x198 bounds; +0x1a0 cascade +0x98/+0x9c; +0x1a4 split (+0x90 table);
+0x1a8 cascade-0 +0x98; +0x1ac cascade +0xe0. Shadow map T# = cascade
+0x8ac (or the default 0x7d4c348 + 0x18).

**Cascade split and fit, decoded.**
- Splits (0x4446a0 static init): manager +0x240c = (910, 3000), count 2;
  scaled by 0.9 / FOV bucket (0.35 / 0.9 / 1.1 / 1.5 / fov).
- +0x80 per cascade (depth units, reversed): 1 = (depth(910'), 2),
  2 = (depth(3000'), depth(910')), 3 = (âˆ’1, depth(3000')). Cross-fade
  width w = min(0.001, smallest range).
- +0x70 view slice: 1 = (near, dist(depth(910') âˆ’ w/2)),
  2 = (dist(depth(910') + w/2), dist(depth(3000') âˆ’ w/2)),
  3 = (near, shadow distance). Shadow distance = sun +0x368, else 20000.
- Fit (0x441080): L = normalize(sun +0x160); q = normalize(L.xy);
  A = (âˆ’q.y, q.x, 0); B = L Ã— A. Light-space bounds of the slice corners
  (0x440050: frustum planes cut at the slice). Size D = max(far-face
  diagonal, body diagonal) using tan(FOV bucket half-angle: 0.175 / 0.45 /
  0.55 / 0.75 / fov/2) Ã— aspect. Scale (1/(D/2Â·(1 + 8/2048)), same,
  âˆ’1/D); offsets âˆ’centre.xyÂ·scale truncated to 1/1024, z = max.z/D
  truncated to 2â»Â²Â³. Clip z = (max.z âˆ’ LÂ·p)/D: larger = nearer the light.
- Caster draw (0x589a50): polygon offset front+back from cascade
  +0x90/+0x94 = (âˆ’100, âˆ’1000) â†’ D3D slope âˆ’6.25 (GCN scale is Ã—16),
  constant âˆ’1000. Depth target cleared to 0 (0x301410), view clip control
  set while drawing (depth clamp).
- Casters use the material pass of type 0x11 (0x10/0x11/0x12 are one
  depth-only program in the materials checked). Their instance record
  (VS 0x11/0x1a) has the position â†’ shadow clip rows at 0/16/32/48 and a
  UV offset at 64.
- Resolve VS: 4 clip positions + 4 UVs from a vertex buffer; view ray =
  cb4 +112 + uÂ·cb4 +64 + vÂ·cb4 +80; PS position = cb4 +96 Â· depth + ray
  (homogeneous). Mask cleared to 0, passes added (window functions of the
  neighbouring cascades sum to 1).

**Runtime (2026-10-10):** `runtime/sun_shadows.*` (setup, fit, cb6),
`GameShaderRenderer::BeginShadowCascade / DrawShadow / RunShadowResolve`,
the mask bound as the lighting pass's T#19. Test hooks: `--orbit yaw pitch
distance` (locks the camera), `--no-shadows`.

Open / stand-ins:
- T#9 stencil is black (bit 2 = back-lit translucency not written yet).
- The depth-bounds test of the resolve is skipped (outside the bounds the
  window term is 0 anyway).
- All pack instances are drawn as casters (the game culls with the
  slice's hull, 0x442210 / 0x5ec130).
- The 0.3 plane pad in 0x440050 (max of +0x98/+0x9c) is not applied.
- Sun +0x368 per weather is not decoded (20000 default used).

### Lights (2026-10-10; point/spot ported 2026-10-11)

**Where they come from.** Point/spot lights are renderables inside the
draw lists, not entities of their own:
- Each model instance has a draw-entry array (+0x20, 0x18-byte entries:
  +0x08 item, +0x11 enabled, +0x15 flags). The scene pass 0x58d2c0 sends
  meshes to 0x1992b0 and entries with flag bit 0 to 0x19a4d0 (lights).
- 0x19a4d0: item â†’ light data (*item); position = instance matrix (+0x30,
  0x40 stride, index item+0x18 >> 16) Ã— joint (+0x60 â†’ +0x10, 0x30
  stride, index & 0xffff) applied to the data's offset (+0x38); radius Ã—
  data +0x44 Ã— 0xda0850. The owner (instance +0x88) is used when its class
  is LIGHT (0x4b). Calls 0x16c430 to build one 0xb0 record + one 0x50
  record into a per-thread batch (+0x90/+0x98, count +0xa0), flushed by
  0x16dcc0 into the lighting singleton 0xe17f90 (+0x330 / +0x338, count
  +0x154, max 2000). Lights with data flag +0x21 & 0x40 also get a shadow
  slot (0x16e0e0, 16-byte entries at +0x308).
- In the packs the light data is a 0xf0-byte block in render data
  (section type 0), reached through the root instance table's draw slots
  (30 of c31's 40) or a model's own draw list:
  - +0x00 id (equals the LIGHT_DATA +0x08 id when an entity owns it)
  - +0x18 header word (0x04a1000c / 0x04a10014 â€¦)
  - +0x38 offset (float3), +0x44 radius scale
  - +0x74 type (1 point, 2 spot, 3 another kind), +0x78
  - +0x7c / +0x88 sRGB colour (two sets; 0x16c430 picks one by its
    argument), +0x94 intensity (2^(I âˆ’ 10) via 0x60d4c0, as the sun)
  - +0x98 / +0x9c cone cosines (1/1 for points), +0xa0 outer angle
  - +0xa8 / +0xac radii, +0xb0 scale, +0xb4..+0xc0 (type 3: box
    extents)
  - +0xc4 / +0xc8 view-distance fade start/end (usually 15000/21000 cm)
  - +0xd0 / +0xd1 flags (written as 0/1 into the record at +0x24/+0x20)
- 0x16c430 converts the sRGB colour to linear (((c + 0.055)/1.055)^2.4,
  c/12.92 below the threshold), scales it by the item byte +0x12 / 255,
  applies the intensity curve, and fades by camera distance. With an
  owning LIGHT entity, the colour is the entity's +0x340 and the flags are
  +0x324/+0x325 instead.
- LIGHT_DATA (`763833f0â€¦`, base = CID offset âˆ’ 0x10, like the sun): HSV
  +0xa0, override +0xb0, intensity +0xd0, scale +0xd8, radii +0xe0,
  cone angles +0xf0 and cosines +0x100, shadow params +0x114 (âˆ’100, âˆ’1000,
  0.2, 0.3). Tiles hold few (c31: none, a25: 9); mission packs hold most.
- Projected/textured lights (0x70-byte records, T#15, count cb+104) are a
  separate list: 0x418290 over the entity list 0x7d44060.

**Ported (2026-10-11).** `runtime/lights.cpp`, `tools/xpps_lights.py`.
c31's root instance table places 188 lights: street-lamp point and spot
pairs, uplights, and interior spots.

Placement (0x19a4d0):
- The 3x4 instance matrix, times the joint (identity for the root
  table), maps the block's +0x38 offset.
- The light's axes are the matrix axes Ã— 1.00005 Ã— block+0x44.
- Point matrices carry the outer radius as their scale, with +0xb0 =
  1/outer radius.
- Spot cones run along âˆ’z.
- 0x16c430 gets the position relative to the view origin (view+0x30).

0xb0 record (0x16c430, as the CS reads it):

| Offset | Field |
| --- | --- |
| +0x00 | position |
| +0x0c | âˆ’1/max(1, r_out âˆ’ r_in) |
| +0x10 | colour Ã— fade |
| +0x1c | r_out/max(1, r_out âˆ’ r_in). The CS uses saturate(dÂ·[+0x0c] + [+0x1c])Â². |
| +0x20 | specular on (block +0xd1) |
| +0x24 | diffuse on (+0xd0) |
| +0x28 | source size (+0xb4); the CS softens with it |
| +0x2c | type |
| +0x30 | spot direction |
| +0x3c / +0x40 | cone scale 1/(cos_in âˆ’ cos_out) and bias; the CS uses saturate(dotÂ·s + b) |
| +0x44 | near cut, radius Ã— +0xa4 |
| +0x48 | block +0x78; the CS masks it with G-buffer flags |
| +0x4c | shadow slot, âˆ’1 for none |

Radii are (a8, ac) Ã— |z axis| Ã— b0. Colour: sRGB â†’ linear (threshold
0.03928), Ã— item byte +0x12 / 64, then 0x60d4c0 with intensity +0x94.
The fade is clamp((e âˆ’ d)/(e âˆ’ s)) over (+0xc4, +0xc8) Ã— the LOD scale.

0x50 cull record:
- Bounding sphere first: (pos, r_out) for points. For spots: cos_out >
  0.7071 gives R = r_out/(2 cos_out), centre pos + dirÂ·R; 0 < cos_out â‰¤
  0.7071 gives R = r_outÂ·sin, centre pos + dirÂ·r_outÂ·cos; otherwise
  (pos, r_out).
- Then four screen-space planes. For points they are a tetrahedron
  around the sphere, normals at 0x997e80, plane (n, âˆ’r âˆ’ nÂ·pos). Each
  plane is mapped by the singleton's +0x180 matrix (0x16bfd0: the
  transposed pixel â†’ position matrix of cb0+32), with w negated.
- A negative sphere radius (shadowed lights) selects the CS's second
  list.

The CS's culling:
- 256 lanes per batch over cb0+28 = ceil(n/256) batches. The index is
  clamped to cb0+24 = n.
- 0x16df30 appends a zero type-1 light at index n, with a zero-radius
  sphere at view+0x110 Ã— 1e10, so spare lanes add nothing.
- Per tile, the CS tests the sphere against the column planes cb0+0x120
  + 16Â·gx (gx, gx+1) and the row planes cb0+0xdb0 + 16Â·gy. It also
  tests the linear depth range along cb0+0 (forward).
- The four planes go against the tile's (x, y, depth) box: lights that
  pass go to list A (the shaded one, â‰¤ 122); sphere-only passes go to
  list C, written to the UAV only.

Tile planes (0x16a4e0):
- cb0 is 0x15c0 bytes, with 0xc9 column and 0x81 row slots.
- Column plane k passes through the camera and the point k/Nx across the
  viewport's top edge: n = normalize(Q Ã— (top-left âˆ’ bottom-left)),
  w = nÂ·Q. Rows run k/Ny down the left edge. Nx and Ny are ceil(size/16).
- Spacing is size/N, not exactly 16 px.
- The frame is camera-relative: w = nÂ·Q is 0 because Q is relative to
  the camera.

Frame: the CS reconstructs camera-relative positions. cb0+32.. comes from
view+0x4b0 at pixel centres (ndc = (2x+1)/W âˆ’ 1), and +112 = camera âˆ’
render origin. The runtime now does the same, with the origin at the
camera and +112 = 0. It used to work in absolute tile space without the
half-pixel offset.

Translator bugs this exposed, both fixed in `gcn_to_hlsl.py`:
- `s_buffer_load_dwordxN` whose offset register is one of its
  destinations reread the clobbered register.
- `vcc_hi` written as a plain scalar (the CS's tile y) was dropped.

Spot cull planes (ported):
- v âŠ¥ the axis is normalize(âˆ’z.y, z.x, 0), where z = âˆ’dir, or (0, 1, 0)
  when the axis is vertical.
- R rotates by 120Â° about dir (Rodrigues; 0x009843e6 gives the cos and
  sin of 0x997c3c = 2.094395).
- cos_out > 0: a cap (dir, âˆ’r âˆ’ dirÂ·pos), then side n1 = vÂ·cos_out âˆ’
  dirÂ·sin_out, n2 = R n1, n3 = R n2, all through pos. These are tangent
  planes of the cone.
- cos_out â‰¤ 0: a back plane (âˆ’dir, cos_outÂ·r + dirÂ·pos), then faces n1 =
  0.8164966 v + 0.5773503 dir (rotated likewise) through pos + âˆš3Â·rÂ·dir.
  The faces lie r from the light.
- Checks: the image is identical to the always-pass stand-in, so nothing
  is over-culled. With the side planes negated the spot pools vanish, so
  the planes are live.

Box lights, type 3 (ported):
- +0xb8..+0xc0 are half sizes in light-axis units, and +0xb4 is the
  falloff distance outside the box. h = 0.5/max(ext, 0.001).
- Record +0x50/+0x60/+0x70 map P to u âˆˆ [0, 1]Â³ (u_k = dot(row, P) + w).
  +0x80/+0x90/+0xa0 map u back to P. The CS clamps u, maps it back to
  the nearest box point, and attenuates by saturate(1 âˆ’ dist/size)Â²
  (+0x0c = âˆ’1/size, +0x1c = 1).
- 0x16c430 forces specular 0 and diffuse 1 (+0x20/+0x24).
- Cull: the sphere is (pos, r_out); with this box's numbers r_out =
  size + half-diagonal. The planes are the six u-space faces pushed out
  by sizeÂ·h (Â±u_k âˆ’ 1 âˆ’ sizeÂ·h, âˆ’u_k âˆ’ sizeÂ·h), minus the pair across
  the largest extent (smallest h), then mapped to screen space.
- c31's only box is a neon-tube sign (half sizes 2.5Ã—25Ã—200, falloff
  200). Its record checks out: u(pos) = 0.5. It touches little geometry,
  so it changes only a few pixels.

Placeholders and stand-ins:
- Item byte +0x12 is taken as 64 (the root table has no item).
- The colour set: 0xefadbc is taken as 0 (+0x88).
- Buffers 11/12/15 (cb0+220 volumes, shadowed lights) are empty, and the
  projected lights (cb0+104) are not ported.

Debug: `INFAMOUS_LIGHT_TYPES=3` keeps only the listed types.
`--orbit-target x y z` (tile cm) orbits a point.

Model draw-list lights: done through the scene graph (next section). Next:
LIGHT-entity-owned lights.

### Scene graph placements (2026-10-11)

The runtime used to draw only the root model (section 0). Every pack also
has a scene graph in its type-14 section that places its other objects.
`tools/xpps_scene.py` reads it, and `runtime/xpps.cpp FindInstances` draws
from it.

- **Header** (+0x10): (ptr, count) pairs. c31: 703 entities, 950
  placements, 7, 57 and 485 entries in the other three.
- **Entity** (0x20 bytes):
  - u64 handle, u64 object id
  - u16 parent entity, u16 first and u16 end placement (the ranges tile 0
    to 950), u16
  - u32 flags, u32
  - Handle 0 with an id names an object in another pack: 336 of c31's
    placements. Not resolved yet.
- **Placement** (0x48 bytes):
  - u64 handle, i16 entity, i16 parent placement, i16 âˆ’1, i16 âˆ’4 (âˆ’2 on
    some volumes), u32 0xff
  - float3 position at +0x14, quaternion (x, y, z, w) at +0x20, float3
    scale at +0x30
  - world = parent world Ã— TÂ·RÂ·S. Proof: the crosswalk signals sit at
    (âˆ’10, 0, 195) under their stoplight.
- **Handles:** a handle is a slot in the type-6 section (the handle
  table). Its value is the object's data offset âˆ’ 0x10, and the object id
  is at data +0x08.
- **Objects with a model node:** the node is at data +0x20, with u32
  0x0100ffff at node +8. Its +0x78 tables (instances, 3Ã—4 joints,
  draw-slot pointers) are the same as the root's. Each draw is placed by
  world Ã— joint, which matches 0x19a4d0 (instance matrix Ã— joint).
  - The 0x0100ffff header is generic object state, so PATH_MESH,
    GUN_COVER and similar objects carry it too. Their slots do not resolve
    to draw records or light blocks, so they add nothing.
  - FRAGMENT_DATA objects (breakable pieces) are never placed, so they are
    not drawn.
- **c31 adds** 388 draws and 29 lights:
  - placement 24: a second root-class model, a D.U.P. checkpoint with
    barricades, 199 draws and 15 lights. These include the 5 light blocks
    that were unreferenced before.
  - two STOPLIGHT_DATA, both knocked over (tilted quaternions, posed
    joints)
  - four signal heads (class ee8b6607c62ac543, model 0x1c72c0)
  - four CROSSWALK_SIGNAL_DATA
  - seven props of class cea8776068cf6222
  - a25 goes from 33 lights to 57.
- **Signal lamps:** each signal head has three spot lights (red, amber,
  green: block header 0x0421000c, diffuse 0, specular 1), one per joint
  1/2/3, and three lens meshes. Ported, see "Traffic signals" below.
- **Light gating:** 0x58d2c0 skips draw entries whose byte +0x11 is 0.
  0x19a4d0 also skips a light when bit (block +0xcc) of the mask
  0xe171d8 is set (0x15da50). Every block seen has +0xcc = 0. Where the
  +0x11 byte is initialised has not been found. 0x12640 is the shader
  resource-binding parser, not the draw-entry builder.

### Traffic signals (2026-10-11)

Ported in `runtime/xpps.cpp` (`StoplightPhases`, lamp linking in
`FindInstances`), `runtime/main.cpp` (`DrawVisible`, game clock) and
`runtime/lights.cpp`.

**The chain:**
1. **ROAD_NETWORK** (runtime class 0x43, vtable 0xd72828; data class id
   0xcc1e1b4e27707355, which has no name in the registry; data base = CID
   offset âˆ’ 0x10). Its init (0x543bd0) resolves the u64 entity ids listed
   in its data blob (data +0x2d8 â†’ blob; +0x18 count, +0x1c offset) and
   keeps those of class STOPLIGHT (0x44) in a list at +0x4a8. This is the
   only class-0x44 check in the binary.
2. **The traffic manager** (0x546f20) collects the networks near the
   player and builds a 0x20-byte entry per stoplight: {network, index,
   state, state time, cycle count, remaining}. A job (0x54b760 â†’
   0x54b7e0) runs 0x54ead0 for every blob intersection of type 3.
3. **0x54ead0, the phase.**
   - Intersection (0x100 bytes at blob + *(blob+0x14)):
     - +0xf0 / +0xf4: count and offset of 0x20-byte approaches
       {+4 stoplight index, +0x10 direction}
     - +0xf8: green seconds g; +0xfc: amber seconds a
   - Axis A is the pair of approaches with the smallest direction dot
     product.
   - t = clock / 1440 / (g + a).
   - An approach is lit when floor(t) mod 2 == (on A != approach 0 on A).
     It is green (2) while frac(t) < g / (g + a), then amber (1).
     Otherwise it is red (0).
4. **0x54a4b0 â†’ 0x4fc3c0** writes the state into the STOPLIGHT (+0x4b8).
   - Ctor default: âˆ’1.
   - The two crosswalk signals at +0x4a8 / +0x4b0 get 1/0 (phase 1, 2)
     or 0/1 (phase 0).
   - It fires sprig event 0x10d899696c3b67b1 on each of them
     (0xaa3a0 â†’ 0xaa260 â†’ handler lookup 0x4cf3d0 â†’ 0x1b2b60).
5. **The STOPLIGHT_DATA script** handles the event (code at 0x1c3560 in
   c31). It reads the state and calls method 0x28d1e734f2155c0d on each
   signal head it resolved at init. The init resolves child entities by
   the head prefab's object id b5de4da5ed58b708, which both heads under
   each stoplight share.
6. **The signal head script** (model 0x1c72c0), method code at 0x1c7880:
   if the state changed, hide element [old] and show element [new] of its
   name arrays.
   - lens meshes 9018f56aâ€¦, a23702a2â€¦, 65786e00â€¦ (blocks 0x401130 /
     0x4011f0 / 0x4012b0)
   - lights 75aa6c76â€¦, 02673336â€¦, b3fbf3d5â€¦ (blocks 0x401370 red,
     0x401460 amber, 0x401550 green)
   - A draw block's name hash is its u64 at +0x00.
   - So the lamp index equals the stoplight phase: 0 red, 1 amber,
     2 green.

**Game clock:** 0x12a160 advances DAT_00e16294 by elapsed seconds Ã— 1440,
carrying the remainder. 0x54ead0 scales it back by 1/1440 (double at
0xae1e70). The runtime keeps seconds since start (`--game-time <s>` sets
the start value, for testing).

**Sprig format notes** (enough to read these handlers;
`tools/sprig_disasm.py` disassembles them):
- Interpreter: 0x1aeae0. It is a typed stack VM with 4-byte opcodes and
  8-aligned payloads. Ops seen:
  - 0x01: literal {size, align}
  - 0x08: frame
  - 0x1b / 0x1e: native call {u32 selector, u64 function slot}
  - 0x1d: method call by name hash
  - 0x26: return
  - 0x28 / 0x29: jumps (s16 / 4 âˆ’ 1 words)
  - 0x2c / 0x2d: array iteration
  - 0x83: array index
- Script object: data node +0x10 â†’ S, *S = table T:
  - +0x08: default data block; +0x10: block size
  - +0x18 / +0x20: entries {u64 hash, u32 block offset, u32 kind}
  - Kind 0x11 is a function: the block holds a 0x18-byte record whose
    first u64 is the code address.
  - Kind 0x8007 is a name array: the block holds a pointer to {ptr,
    count, type}.

c31 has one signalised intersection (g 10 s, a 5 s, two perpendicular
approaches). Both approaches form axis A, so both stoplights share a
phase: green 0â€“10 s, amber 10â€“15 s, red 15â€“30 s. Four heads (two per
stoplight) each have 3 lens meshes and 3 lights. Checked with
`INFAMOUS_LIGHTING_DEBUG` (`<file>.signals.txt` lists the lamp draws
and phases) and renders: green highlights at t = 3 s, red at t = 20 s.

Not yet ported:
- ~~the crosswalk signals' own handler~~ ported, see "Crosswalk signals"
- the manager's distance gate: the runtime treats every network as
  active
- before activation, stoplight state âˆ’1, where the instance flags decide
  what shows (red lens on)

### Crosswalk signals (2026-10-11)

Ported in `runtime/xpps.cpp` (`crosswalk_names` in `FindInstances`) and
`runtime/main.cpp` (`DrawVisible`, `first_phases_`).

- **CROSSWALK_SIGNAL** is runtime class 0x45. Factory 0x2c5ae0 allocates
  0x4c0 bytes. Ctor 0x4fc580 sets state +0x4a8 = −1 and time +0x4ac =
  −14400. Its vtable (0xd6fd70) differs from STOPLIGHT's only in the
  destructors and class-id getters, so it has no native behaviour beyond
  that state.
- **0x4fc3c0** (called per stoplight by the traffic job) sets crosswalk
  A (+0x4a8) to 1 and B (+0x4b0) to 0 in phase 1/2, and the reverse in
  phase 0. It fires event 0x10d899696c3b67b1 on a crosswalk only when its
  state changes.
- **The script.** c31 has one CROSSWALK_SIGNAL_DATA object (0x1cafb0),
  shared by the four placements. Its script table has two entries:
  0x730012c (kind 0x2045) and the event handler (kind 0x11, code
  0x1cb460).
- **The handler:** `switch (state) { case 0: toggle(73d3627962ef);
  case 1: toggle(73d3627962ef); }`. Both cases are byte-identical. The
  name is the hash of draw block 0x418410, instance 0 of the model, which
  has instance flags 1 (hidden at load). Draw 0x4185a0 shares its material
  and is always visible.
- **Op 0xae is a switch.** b[1] is the value type and b[2] the pop size.
  Then an i32 count, (count − 1) × {8-aligned u64 pointer to a value array
  {ptr, count, type}, 2-aligned s16 jump}, and a 2-aligned s16 default
  jump. The target is the s16's address + its value. 0x4d11b0 matches
  the value.
- **Op 0x1b, native call:** 8-aligned {u32 selector, u32, u64 function},
  called as function(object, args, selector). The function slot is 0 in
  the file and has no ILNK site, so it is filled at load.
  - Selector 1 toggles a mesh's visibility. Proof: the signal-head method
    (0x1c7880) calls selector 1 both on lens[old], before storing the new
    state, and on lens[new], after.
  - Selector 3 is set-light-enabled(bool).
- **Result:** the mesh is toggled once at the first update (from −1) and
  again at each lit/red change. For both crosswalks it therefore shows
  while (phase > 0) equals the value at the stoplight's first update.
  This holds whichever crosswalk is A and whichever is B. The runtime
  takes the first frame's phases as the first update.

Checked in `<file>.signals.txt`: four crosswalk meshes are found, two
per stoplight.

### World mode on the game's shaders; tile heights (2026-10-11)

`--world data\seaport_tile_layout.csv --game-shaders default` streams the
city with the game's shaders. Tiles keep their packs, and a loader thread
prepares each tile's probe inputs. Draws are frustum-culled and skipped
below ~1.5 px; that cull is ours, not the game's LOD.

**Holes were a layout error, not a renderer bug.** Sky showed through the
ground at the c31/c32 and c31/c37 seams. Bright HDR sky behind the gaps then
bloomed over half the frame. The stand-in renderer has the same gaps; they
only show as pale sky there.
- Every tile has its own vertical origin. `world_seaport` (absolute
  coordinates) puts the street at 6.15 m on the c31 side of x = 250 m and at
  0.18 m on the c30 side. c31's own street is at about 0.1 m, so c31 needs
  +6 m.
- The layout pipeline solved only x/y; `dz_cm` was 0 for every tile.
- `tools/register_tiles` now prints `dz_mode_cm` in candidates mode. This is
  the most common world − tile height difference in 1 cm bins. Streets match
  exactly while LOD rooftops do not, so the mean (`dz_cm`) is off by metres.
- On the waterfront the offsets are exact multiples of 6 m: 34 tiles at 0,
  14 at 600, 12 at 1200 and 3 at 1800 cm, each within ±8 cm. Values within
  30 cm of a multiple are snapped to it. The hilly `b` district and 6 `c`
  tiles keep the raw mode (e.g. b18 −49.48 m). Those are less certain: their
  mean and mode differ by metres.
- `data/seaport_tile_layout.csv` now has `dz_cm` for 82 tiles. The streamer
  adds it to each tile's origin, and to the stand-in mesh, ground and wall
  fields.
- Recompute with:
  `REGISTER_TILES_GRID_CM=10000 REGISTER_TILES_CANDIDATES=<tile cx cy lines>
  register_tiles world_seaport.xpps <tiles>`.

**Debug aids** (runtime, game-shader path):
- `INFAMOUS_PICK="x y"` writes `<INFAMOUS_LIGHTING_DEBUG>.pick.txt` (or
  `pick.txt`). It lists every placed draw whose CPU-decoded triangles cover
  that window pixel, nearest first. Each line gives tile, instance, record,
  material, flags and visibility, plus where the ray crosses tile-space
  z = 0 / −10 / −30 m. It also waits for `INFAMOUS_LIGHTING_DEBUG_SECONDS`.
- `INFAMOUS_DRAW_FLAGGED=1` also draws instances with non-zero flags.
- The window title counts draws without a shader.

**Still open in world mode:**
- `world_seaport` is not drawn on the game path, so the view ends at the
  250 m stream radius. It holds the game's LOD system (`LO` 626, `LO_GROUP`
  273, `LO_GROUP_DATA` 1940 placed 1658 times) and instanced props
  (`PROXY_SITE` 730, `PROXY_FILE_DATA` 213); none of it is reversed.
- Decals: done, see "Decals and pass classes" below. The 2-export quads in
  front of windows turned out to be forward-lit materials, not decals.
- ~~NaN in the ambient target (MRT4)~~ fixed: the tetrahedron matrices are
  chunked, see "Probe matrices are chunked" below.
- The 336 handle-0 entities in c31: 53 resolve through the core packs'
  handle tables to `PROXY_FILE_DATA`. The rest are external in
  `world_seaport` too; their definitions are not found yet. The u16 at
  entity +0x16 is not a class id.
- 18,730 draw inputs are still unreversed. A frame takes about 86 ms at
  19 tiles.

### Probe matrices are chunked (2026-10-11)

The NaN in MRT4 (247 pixels at the c37 view, e.g. material 0x774180) came
from the probe data, not the shader.
- Volume +0xb0 is `(pointer, count)` to a list of **chunk pointers**, not one
  pointer. Each chunk holds up to 0x100000 / 48 = 21,845 tetrahedron
  matrices (1 MiB). Tetrahedron i is in chunk i / 21845 at (i % 21845) × 48.
- c31 (10,743 tetrahedra) has one chunk. c37 (25,931) and c18 (39,122)
  have two; c37's are at 0x300000 and 0x66af30.
- Read as one array, c37's tetrahedra ≥ 21,845 got unrelated bytes
  (denormals, NaN). Every chunk-2 matrix matches the matrix computed from
  the probe positions (4,046 of 4,046).
- The VS's barycentrics were then NaN. HLSL `saturate(NaN)` is 0, so all four
  weights were 0, and rcp(0) × 0 = NaN.
- The same garbage rows made the greedy point-location walk cycle in c18.
  With the right rows, 20,000 random greedy walks in c18 never cycle. The
  randomised walk is gone; `Locate` uses the face with the most negative
  barycentric again.
- The VS reads slot 0x23 as one buffer, so the runtime joins the chunks
  (`ProbeInputs::matrices`). How the engine builds that GPU buffer from the
  chunks is not traced.
- Result: 0 NaN/Inf pixels in MRT4 at the c18, c37 and world views.
  `tools/xpps_probes.py` reads the chunks too.

### Forward-lit pass: engine inputs (in progress, 2026-10-11)

Studied on the most common forward PS in c37, `c30488d150d17328`
(18 materials, e.g. 0x796950). Its material has pass types 0 and 20. The
2-export PS is the type-0 pass itself.

**PS inputs**, by `(usage → HLSL)`:

| Input | Use in the PS |
| --- | --- |
| T#0 (cmp sampler S#8) | sun-shadow cascade depth map, 4 × `SampleCmpLevelZero` |
| T#3, T#8, T#9, T#10, T#11 | 2D, sampled at the mesh UV (attr3): material textures; T#9 .yw = normal xy |
| T#5, T#6, T#7, T#44 | 2D arrays, `SampleLevel` |
| T#45 | 2D, `SampleLevel` |
| T#4, T#43 | buffers: light lists (28 and 40 loads) |
| cb0 | +128 camera position, +140 time |
| cb5 | +44, +60, +64/68, sun direction +80, sun colour +96 |
| cb6 | +128..204 and +400..420 (the shadow-resolve fields) |
| cb9 | +0..44 |
| cb13 | material constants |
| VS attr4/5/6 | the probe SH (as for MRT4); `max(cb5 +44, ·)` |

**Engine constant-buffer slots** (registered by 0x11e820). Each record is
`{vtable, API slot, field table, field count}`. A field is
`{u64 name hash, u32 select bit, u32 offset, u32 width, u32 count}`.

| Slot | Record | Fields | Filled by |
| --- | --- | --- | --- |
| 0 | 0xe15c18 | 16 | 0x11c120 (per draw, 0xf0 bytes), bound by 0x448080 / 0x448260 |
| 1 | 0xe15c38 | 8 | |
| 2 | 0xe15c58 | 5 | |
| 4 | 0xe15c78 | 3 | 0x11d360 (view block, 0xb0 bytes; the shadow resolve's cb4) |
| 5 | 0xe15cb8 | 11 | 0x11d630 (0x70 bytes), bound by 0x445be0 |
| 6 | 0xe15c98 | (0x43e3a0) | 0x43e3e0 (0x330 bytes), bound by 0x43f7c0 |
| 7 / 8 / 9 / 10 | 0xe15cd8 / cf8 / d18 / d38 | 4 / 3 / 6 / 20 | not traced |

`0x11bed0(block, stage, slot)` uploads a block for PS (2) and VS (1).
Each pass object selects fields by bit masks: cb0 by +0xd4, cb4 by +0x138,
cb5 by +0x134, cb6 by +0x144.

**cb0 (0x11c120)**, by select bit:
- 1: +0x00 matrix (view +0x200.., or +0x430.. in camera-relative mode)
  × a constant remap
- 0x4000: +0x40 matrix (view +0x300..)
- 2: +0x80 camera position (view +0x130, minus origin +0x420 if relative)
- 0x10: +0x8c elapsed seconds, wrapping (0x197170)
- 4: +0x90 viewport scale/offset
- 0x1000: +0xa0 pixel → NDC
- 0x800: +0xb0 1 / target size
- 8: +0xb8 target size / noise-texture size (*(0x7d4c368))
- 0x20: +0xc0 world origin (view +0x420). This is the VS's cb0 +192.
- 0x40 / 0x80 / 0x100 / 0x200: +0xcc / +0xd0 / +0xd4 / +0xd8 from the
  environment object 0x7f8e560 (0x598ea0 / 0x598ed0 / 0x598b50 / product
  with 0x598e70)
- 0x400: +0xdc (view +0x760)
- 0x2000: +0xe0 (0x1971c0)
- always: +0xe4 = 1, or a reciprocal constant when flags 0x1d0cbd7/8 are set

**cb5 (0x11d630)** repeats lighting-CS fields (see "Lighting cb0 fields"):
- +0x0c = G[0xa8] × S[0xf8]; +0x1c = G[0xa8] × S[0xf4]
- +0x20 = 0x26faf0(settings) float3; +0x2c = 0 (ambient floor);
  +0x30 = 0x26fba0(settings) float3; +0x3c = 0x5be90(0xe10e80)
- +0x40 = the 0x1d1df00 pair
- +0x50 = sun direction (sun +0x160); +0x60 = G[0xa4] × sun +0x340
  (G = 0xe87aa0, so 0xe87b44 = G[0xa4] and 0xe87b48 = G[0xa8])

**Shadow cascade for a draw.** 0x19b930 (pass setup: cb5 → cb4 → cb6/T# →
engine T#s → blend) takes the cascade from the draw context, `{gfx, view,
cascade, range}`.
- 0x43f7c0 binds cascade +0x8ac as the shadow T#, or the default
  0x7d4c348 + 0x18 when there is no cascade.
- Flush 0x198bc0 passes no cascade.
- Flush 0x1962d0 uses `DAT_07d45060[entry >> 60]`, but only for pass
  classes 0x3c9–0x3d2 with object +0x119 set. That array is written by
  0x43b7b0 / 0x4381b0.
- Which flush draws the forward bucket is not traced. The pass's class
  index is not stored in the pack: descriptor +0x20 is 0 and +0 is a hash
  not found in the eboot.

**Queue key (0x1992b0).** Buckets 0x13 / 0x17 sort by negated squared
distance (back to front). Bucket 0xe sorts front to back. Other buckets sort
by pass slot << 48 | a u16 of the draw entry's second object (+0x48) << 32 |
a u16 of its first (+0x54) << 16. 0x16f5d0 builds per-object light/probe
records (0xe0 bytes) for draws that need them.

**Outputs.** MRT0 = lit colour with alpha 1. MRT1 = a second colour with
alpha 1 (a transmittance-like term: the lit colour is built from
`base × (1 − MRT1.x)`). Pass blend from object +0x11c: 0 = One + One,
1 = DestColour × src. How the two targets are composited is not traced.

Not yet ported. Next: the forward bucket's flush and cascade, the
T#4/T#43 light-list layout (likely the 0x16f5d0 records), T#5/6/7/44/45,
cb9, and the MRT1 composite.

### Decals and pass classes (2026-10-11)

Ported in `runtime/game_shaders.cpp` (`Classify`, `BeginDecals`,
`EndDecals`, decal binding and write masks in `DrawRecordWith`) and
`runtime/main.cpp` (two-pass draw loop in `RenderGameShaders`).

**Shader object passes.**
- Object +0x80 / +0x88 is an array of 0xb8-byte pass descriptors. Each
  descriptor holds:
  - +0x28: pass type
  - +0x30..+0x58: pointers to the stage register blocks; +0x40 is the PS
  - +0x60..+0xb0: (length, pointer) binding byte tables
- The 24-byte table at object +0x68 maps pass type → pass index (0xff =
  none). Types seen: 0 (G-buffer), 5, 16 / 17 / 18 (shadow casters), 19,
  20, 21, 23.
- 0x4468e0 builds the runtime pass objects. It normalises PS
  `DB_SHADER_CONTROL` (desc +0x40 → +0x30) and registers each pass in a
  render bucket, `DAT_00aad830[pass +0x110]`. 0x446e80 looks a type up
  through the +0x68 table.
- 0x1ed740 draws a material's type-0 pass, through `table[0]`.
- 0x1992b0 queues a draw into its bucket. Sort key = pass slot (+0x28) <<
  48 | a u16 of the draw entry's second object (+0x48) << 32 | a u16 of its
  first (+0x54) << 16. The objects behind those u16s are not identified,
  and ordering is not ported.

**Material groups by pass-0 PS** (c31/c32/c37 survey, `COL_FORMAT`
exports):

| Exports | Pass types | Materials | What |
| --- | --- | --- | --- |
| 5 (0x44454) | 0, 5, 16–19, 21, 23 | 1330 | opaque G-buffer |
| 6 (0x444454) | 0, 16, 17, 18, 21 | 166 | opaque, MRT5 too (MRT5 not bound yet) |
| 4 (0x4454) | 0, 21 | 109 | G-buffer decals |
| 2 (0x44) | 0, 20 | 47 | forward-lit (glass, windows) |
| 1 (0x4) | 0 | 19 | albedo only |

**Decals.**
- The decal PS reads the G-buffer at its own pixel with `Load` from T#
  API slots 18–21. These come after the material's own textures. Survey of
  175 decal materials in c17/c24/c31/c32/c37: always slots 18–21, always
  `Load`. It blends in the shader and exports the result.
  - Slot 18 = MRT0. Albedo rgb is lerped to decal albedo × vertex colour,
    by albedo alpha × vertex alpha.
  - Slot 19 = MRT1. The octahedral normal xy is decoded, blended and
    re-encoded.
  - Slot 20 = MRT2. Specular/gloss zw is lerped.
  - Slot 21 = MRT3. Its .w is the material tag: 1/3 for ordinary opaque.
    `saturate(3w − 2)` weights the normal blend.
- Every other channel is exported as constant 0: MRT1 zw, MRT2 xy and all
  of MRT3. Writing those blacks out the lit result under every decal (MRT2.x
  and the MRT3 tag feed the lighting pass). So only the blended channels
  are written: MRT0 rgb if the PS reads slot 18, MRT1 xy for 19, MRT2 zw
  for 20, never MRT3/MRT4.
  - This mask is inferred from the shaders. The engine's mechanism is not
    found yet. `setRenderTargetMask` (0x6227e0, `CB_TARGET_MASK`) is called
    with the render-target set's default (+0x24) around draws.
- On the PS4 those T#s are probably the targets being rendered. D3D11
  cannot read and write one resource, so `BeginDecals` copies MRT0–3 once
  after the opaque draws. Overlapping decals therefore read the pre-decal
  G-buffer, not each other.
- Decal vertex shaders read the per-instance record from VS buffer slot 0
  (same layout as 0x11 / 0x1a). It used to be zero-bound, so every decal
  collapsed: 0 samples, measured with `INFAMOUS_DECAL_QUERY=1`. 28 of 31
  VS that use slot 0 have this layout. The other 3 are shadow-pass shaders
  that read the shadow record there.
- Result: c32's road markings, kerb grime and sidewalk debris render and
  light correctly. 579 decal draws at the c31 test view.

**Depth test.** The main pass compares GreaterEqual with z-write on (Gnm
DepthStencilControl (1, 6) in 0x1edfb0 and 0x19b930). The runtime used
strict Greater; now GreaterEqual.

**Forward-lit materials** (2 exports) are skipped in the G-buffer pass and
counted in the title: 8600 draws at the c31 view. Their PS samples the
shadow maps (comparison sampler), light buffers and cb0/5/6/9. They need
the forward pass after lighting.

**Gnm helpers identified** (statically linked command builder,
0x622000–0x636000):
- 0x6228a0: `setBlendControl` (`CB_BLEND0_CONTROL` + slot)
- 0x6227e0: `setRenderTargetMask` (0x8e)
- 0x635220 / 230 / 250 / 270 / 2a0: BlendControl init / enable / colour
  equation / alpha equation / separate alpha
- 0x635a30 / a40 / aa0 / ab0 / a60: DepthStencilControl init / depth
  (write, compare) / …

Pass classes that blend in hardware select it from pass object +0x11c in
0x19b930: 0 = One + One, 1 = DestColor × src.

### Sun colour and scale (2026-10-10)

0x1b8e60 sets G[0xa4] (the sun-colour scale in the lighting cb +160) to
the current sun's data +0xd8. With no sun it is 1 (0x99acf0).

**Correction:** LIGHT_DATA records, like SKYBOX_DATA, start at the CID
offset âˆ’ 0x10. The object id at +0x18 is the weather entry id. The earlier
"colour âˆ’1, intensity 0 placeholders" were read at the wrong base.

| Weather | HSV (+0xa0) | +0xd8 | I (+0xd0) |
| --- | --- | --- | --- |
| dismal | 25Â°, 0.5, 1 | 1 | 0 (the script sets 7) |
| sunset_candy | 20Â°, 0.5, 1 | 1 | â€” (script 12) |
| prototype | 28Â°, 0.15, 1.15 | 1 | 15.8 |
| blustery | 20Â°, 0.25, 1 | **0**: no direct sun; 0x191100 also skips the shadow pass | â€” |
| early_morning | 20Â°, 0.65, 1 | 1 | 6.75 |
| hazy_sunset | 20Â°, 0.5, 1 | 1 | â€” (script 12) |
| hdr_night | (no sun record) | â€” | â€” |

The +0xb0 override is âˆ’1 everywhere.

**Sun colour** = 0x60d4c0(HSVâ†’RGB, I) Ã— G[0xa4].
- `tools/weather_exposure.py` writes `sun_hsv` and `sun_scale`, and
  `sun_color` 2^(I âˆ’ 10) from the record when no script value exists.
- `main.cpp SunColour()` applies it.

Debug method: `INFAMOUS_LIGHTING_DEBUG=<file>` now logs on the 60th pass
and writes each target raw (`<file>.<name>.bin`: u32 width, height, pitch,
rows). Pixel shaders were tagged with an id in MRT0.w (always 0) to measure
per-shader coverage.

State:
- The shader runs and writes every geometry pixel. MRT3 is flat
  material-constant colours, so T#8 is not MRT3.
- With T#8 black the lighting term is exactly 0. Something zeroes it.
  Candidates: the flags placeholder (bits 0/2 select paths); per-tile
  data â€” cb0 is larger than 256 bytes, with per-tile tables at
  0x120 + tileÂ·16 and 0xdb0 + â€¦ filled by the CPU loop in 0x16b0xx;
  the reconstructed positions and normals; or the saveexec bug.
- Next: probe intermediate values (as with the label probes) to find the
  zero factor, then fill the per-tile cb0 tables as the game does.

- The Unicorn emulator (2.1.4) is installed locally for the next step:
    emulate the spawn of a TIME_OF_DAY_PARAMS / LIGHT entity from its data
    (factory 0x2cb430 / 0x2c5de0 plus base init 0x2768d0), with
    memory-read hooks on the script blocks to catch the executor and read
    the resulting fields.

Interpreter search (2026-10-10, superseded by the above):
- Byte-opcode jump tables checked:
  - 0x434b76, 0x58a0fd, 0x58b7ea (ops 0â€“0x15): a transform/matrix-stack
    traversal (frames of 5 qwords, 4Ã—4 matrices), not property records.
  - 0x95b1af / 0x95f2b6 (ops 0â€“0x25): most of 0x10â€“0x23 go to the default
    case, so they don't fit the resolved property opcodes.
- No code reads the patched offset (record +4) and stores through it
  within a few instructions. The executor probably computes the address
  and calls typed helpers.
- Typed property helpers near the light code:
  - 0x267500: a colour pair is valid if all components are â‰¥ 0.
  - 0x267540: return pair[0], or pair[1] when global flag
    *(0xefacf8+0xc4) is set.
  - 0x267560 / 0x2675e0: pack the pair to RGBA8.
- The six LIGHT_DATA placeholders have âˆ’1 colours at both +0xa0 and +0xb0
  and 0 intensity. +0xc0 holds a small vector (0,0,1), (15.8,0,1),
  (6.75,0,1).

Other uses: a second per-frame updater (0x11d6xx) reads the same sun (+0x160,
+0x340 Ã— G[0xa4]) together with environment getters 0x26faf0 / 0x26fba0 /
0x26fda0 on the settings object 0x1d1ebf0. 0x5bbe0 is a lazily created
engine object (allocate 0x68, initialise 0x449e60), whose +0x44..+0x64
feed the cb0 sky coefficients. Then follow the lighting class's virtual methods to the
dispatch call and its constant upload, and the script class's methods to
the interpreter loop.

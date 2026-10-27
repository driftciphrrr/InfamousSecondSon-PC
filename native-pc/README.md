# inFAMOUS Second Son: reverse-engineering research

This directory is a separate reverse-engineering research effort. It does not
change or depend on the PS4 emulator, and it does not use code from the
unreleased video project.

## First milestone

Build a reproducible inventory of a user-owned PS4 game dump and identify the
formats and boundaries that a native implementation would need to handle.
The current `eboot.bin` begins with the PS4 SELF signature (`4f 15 3d 1d`),
not a plain desktop executable. That means the next work is format analysis
and original format documentation; the game code is not directly buildable as a PC
application.

## Scope and rules

- Do not copy game assets or executable contents into this repository.
- Do not use leaked/proprietary source code or another unreleased project's
  implementation.
- Keep findings about file formats and behavior separate from any future
  reimplementation code.
- A real native port needs substantial reimplementation of platform services,
  graphics, input, audio, streaming, and gameplay systems. The analyzer here
  and diagnostic renderer are foundation tools, not a port or compatibility
  runtime.

## First tool

`tools/inspect_dump.py` reports file counts, sizes, common extensions, and
recognized file signatures without extracting, modifying, or uploading files.
Run it against your own extracted game folder:

```powershell
python tools/inspect_dump.py "E:\Games\infam\CUSA00004"
```

The report intentionally avoids hashing every file: the game folder is large,
and a full content hash pass would add time without helping the initial format
survey.

## Standalone Windows asset inspector

The first native utility is an independent Windows GUI. It opens a local game
resource and displays its file size, first 64 bytes, bounded printable
strings, and likely localized-text/key adjacencies. The pair view is explicitly
heuristic and includes the raw bytes between adjacent candidate pairs; it reads
at most 16 MiB per selection and never writes to the game folder. This helps
map resource layouts; it is not a game runtime or full asset decoder. For PSARC
files it also shows the header fields and checks declared TOC/table bounds; the
GUI does not decompress or extract archive contents. For KCAP resources it
also displays the raw candidate offset/count and bounded first/last 12-byte
triples when the proposed region fits the inspected prefix; these are
explicitly undecoded observations, not a parser for game assets.

Build from this directory with CMake and a Windows C++20 compiler:

```powershell
cmake -S asset-inspector -B build\asset-inspector
cmake --build build\asset-inspector --config Release
```

Then run `build\asset-inspector\Release\infamous_asset_inspector.exe` (or the
equivalent output path for the selected generator).

With the Visual Studio project in this folder, open
`asset-inspector\infamous_asset_inspector.vcxproj` and build the `Release`
configuration, or run MSBuild on that project. The current workspace build is
at `asset-inspector\x64\Release\infamous_asset_inspector.exe`.

## Native .xpps mesh loading

The KCAP container and mesh format are decoded (details in
`RESEARCH_NOTES.md`). View game meshes natively:

```powershell
runtime\x64\Release\infamous_native_runtime.exe --xpps "E:\Games\infam\CUSA00004\art\cache\reggie_truck.xpps"
```

World mode streams the placed city tiles (`data/seaport_tile_layout.csv`):
a worker thread loads tiles within `--radius` metres of the camera (default
250) and frees those beyond radius + 100 m, while the whole-city low-detail
mesh from `world_seaport.xpps` fills every cell whose tile is not loaded.
`--around` picks the starting tile. World mode is always in fly mode
(metres; default 40 m/s):

```powershell
runtime\x64\Release\infamous_native_runtime.exe --world data\seaport_tile_layout.csv --cache "E:\Games\infam\CUSA00004\art\cache" --around c31
```

Textures: the runtime loads `data\texture_index.csv` (override with
`--textures <csv>`), built once from your dump with
`python tools/index_textures.py "E:\Games\infam\CUSA00004\art\cache" data\texture_index.csv`
(it lists texture hashes and file offsets only). Colour maps are decoded
natively (BC1-BC7/RGBA8, GCN tiling index 13); T toggles texturing.
`python tools/xpps_texture.py <pack> 0x<site> out.png` exports one texture
for inspection.

Characters: `--xpps ...\hero.xpps` shows Delsin posed and textured. In
world mode, if `hero.xpps` is in the cache folder, you play as Delsin,
starting on the lowest flat spot near the `--around` tile:
WASD moves relative to the camera, Shift runs, Space jumps, left-drag
orbits the follow camera, the wheel zooms, and C switches between Delsin
and the free-fly camera. The walk/run cycle is procedural (limb swing, elbow bend, torso lean
and twist, step bob, landing dip from the decoded skeleton), not the
game's animation clips. Movement has momentum (acceleration, less air
control). Ground following uses walkable surfaces of streamed tiles; walls
(steep geometry at waist-to-head height) and ledges taller than a step
block movement, and Delsin slides along them.
`--autowalk` holds W for automated testing.

Goal: everything exactly as the original game; nothing invented. Parts
that are still stand-ins until the game's own systems are reversed and
reimplemented:
- Lighting in `runtime/renderer.cpp` (hand-written shaders). It is to be
  replaced by the game's own shaders, translated from the dump. Keys 1-4
  switch stand-in weather presets; H toggles shadows.
- Traversal in `runtime/player.cpp`. Smoke dash: hold E or the right mouse
  button. Climbing: jump at or push into a wall; W climbs, Space boosts
  up, A/D shimmy, S lets go. Mantling and vaulting onto ledges.
  `--autodash` and `--trace <file>` are test hooks.

Rendering with the game's own shaders (in progress):

```powershell
python tools/build_shader_cache.py "E:\Games\infam\CUSA00004\art\cache" c31.xpps
runtime\x64\Release\infamous_native_runtime.exe --xpps "E:\Games\infam\CUSA00004\art\cache\c31.xpps" --game-shaders default
```

The first command translates and compiles each material's main-pass
shaders into `%LOCALAPPDATA%\InfamousNative\shader_cache` (outside the
repo). The runtime then draws the tile with them into the game's
5-target G-buffer. G cycles the target on screen; M toggles back to the
stand-in renderer.
- `--gbuffer <0-4>` picks the starting target.
- City tiles also get the game's baked ambient light probes, with the SH
  values from `sh-world_seaport(<weather>).xpps`.
- `--weather <blustery|candy|dismal|early_morning|hazy_sunset|night|prototype>`
  picks the weather (default blustery). The result shows in target 4.
- `python tools/xpps_probes.py <tile> [sh pack]` decodes and checks the
  probe data.

The game's deferred lighting pass is not hooked up yet.

The game's shaders: `python tools/xpps_shader.py <pack>` lists and decodes
the compiled GCN shaders in a pack (`--dump <n>` disassembles one,
`<cache dir> --survey` covers the whole dump).
`python tools/gcn_to_hlsl.py <pack> <n> [out.hlsl]` translates one of a pack's
pixel shaders to HLSL (add `--vertex` for vertex shaders). `--check` translates
and compiles them all. The generated HLSL comes from your game files, so
write it outside the repository and don't commit it.

Fly controls: WASD move, Q/E down/up, Shift faster, Ctrl slower,
left-drag to look, mouse wheel changes speed. In single-resource views F
toggles between orbit and fly.

Resources with an instance table (vehicles, city tiles such as `c17_i.xpps`
or `a15.xpps`) open fully assembled. Controls: left-drag orbits, wheel
zooms, Space toggles spin, PageUp/PageDown cycle individual mesh objects,
Home returns to the assembled view (or all draw records), P toggles huge
proxy quads, F2 toggles wireframe, Esc quits. Python equivalents: `tools/xpps_pack.py` (container + relocations),
`tools/xpps_mesh.py` (draw records, optional `--obj` export to a path you
choose; do not commit exported geometry), `tools/survey_xpps_meshes.py`
(coverage over the whole dump).

## Standalone Direct3D runtime bootstrap

`runtime` is a separate Win32/Direct3D 11 program with an original rotating
colored-cube scene. It establishes device, swap-chain, render-target, depth,
shader, and frame-loop code for future work. It loads no game content and does
not invoke the PS4 engine, so it is strictly a renderer bootstrap, not a playable
representation of the game.

Build `runtime\infamous_native_runtime.vcxproj` in Visual Studio with the
`Release | x64` configuration. The current build is at
`runtime\x64\Release\infamous_native_runtime.exe`. It compiled with zero
warnings and zero errors. The user confirmed that the cube renders in the
window. This verifies only the D3D diagnostic scene, not game content.

The runtime also accepts `--mesh <path.obj>` to load an experimental
Wavefront OBJ into the rotating preview. The bounded exporter can generate
candidate OBJs from selected local `.xpps` row ranges; these small fragments
are useful for checking the preview path but are not yet verified game meshes.

Other read-only probes:

```powershell
python tools/probe_psarc_manifest.py "E:\Games\infam\CUSA00004\art\cache\psarc\english_a.psarc"
python tools/probe_psarc_entry_formats.py "E:\Games\infam\CUSA00004\art\cache\psarc\english_a_p.psarc"
python tools/validate_psarc_archive.py "E:\Games\infam\CUSA00004\art\cache\psarc\english_b.psarc"
python tools/probe_xpps_headers.py "E:\Games\infam\CUSA00004"
python tools/map_xpps_header_words.py "E:\Games\infam\CUSA00004" --family 3
python tools/probe_xpps_candidate_array.py "E:\Games\infam\CUSA00004"
python tools/probe_xpps_candidate_payloads.py "E:\Games\infam\CUSA00004\art\cache\a1.xpps"
python tools/probe_xpps_payload.py "E:\Games\infam\CUSA00004\art\cache\a1.xpps"
python tools/probe_xpps_string_section.py "E:\Games\infam\CUSA00004\art\cache\lang_english_text.xpps" --offset 0x528
python tools/probe_xpps_text_pairs.py "E:\Games\infam\CUSA00004\art\cache\lang_english_text_p.xpps" --from-offset 0x292
python tools/probe_xpps_record_fields.py "E:\Games\infam\CUSA00004\art\cache\lang_english_text_p.xpps" "E:\Games\infam\CUSA00004\art\cache\lang_french_text_p.xpps" "E:\Games\infam\CUSA00004\art\cache\lang_russian_text_p.xpps"
python tools/compare_xpps_variants.py "E:\Games\infam\CUSA00004\art\cache\spec-world_seaport(blustery).xpps" "E:\Games\infam\CUSA00004\art\cache\spec-world_seaport(night).xpps"
python tools/classify_xpps_row_ranges.py "E:\Games\infam\CUSA00004\art\cache\reggie_truck.xpps" "E:\Games\infam\CUSA00004\art\cache\undercover_van.xpps" "E:\Games\infam\CUSA00004\art\cache\reggie.xpps" "E:\Games\infam\CUSA00004\art\cache\world_seaport.xpps"
python tools/probe_xpps_small_index_runs.py "E:\Games\infam\CUSA00004\art\cache\reggie_truck.xpps" "E:\Games\infam\CUSA00004\art\cache\undercover_van.xpps" "E:\Games\infam\CUSA00004\art\cache\reggie.xpps"
python tools/probe_xpps_mesh_batch_layouts.py "E:\Games\infam\CUSA00004\art\cache\undercover_van.xpps" --batch 0x3c:18 --batch 0xcc:18
python tools/export_xpps_candidate_mesh.py "E:\Games\infam\CUSA00004\art\cache\undercover_van.xpps" "$env:TEMP\infamous-undercover-candidate.obj" --row 10 --index-offset 0x3c --index-count 18
python tools/export_xpps_candidate_mesh.py "E:\Games\infam\CUSA00004\art\cache\undercover_van.xpps" "$env:TEMP\infamous-undercover-batch2.obj" --row 10 --index-offset 0xcc --index-count 18 --vertex-stride 8
runtime\x64\Release\infamous_native_runtime.exe --mesh "$env:TEMP\infamous-undercover-candidate.obj"
```

The PSARC probe decodes only the archive's filename manifest in memory. The
PSARC entry-format probe reads and discards bounded decoded entry prefixes to
summarize RIFF/WAVE signatures, chunk sequences, and WAVE header fields; it
does not write files or decode audio. The
PSARC validator checks each block and decoded entry length, also without
extracting. The `.xpps` probes read headers and bounded prefixes; they do not
decode or copy resource payloads. `probe_xpps_candidate_array.py` checks a
candidate offset/count/12-byte grouping against file bounds and reports raw
values only; it does not assert that the region is a decoded table.
`map_xpps_header_words.py` reports raw aligned dword frequencies in the first
0xb4 bytes, grouped by the value at 0x06; it does not assert that 0xb4 is the
header size. `probe_xpps_candidate_payloads.py` fingerprints leading bytes and
short-prefix entropy at filtered third-word candidate positions; those
positions and their next-start spans are hypotheses, not verified payload
bounds. It recognizes zstd and LZ4 frame magics and valid zlib headers, but
cannot identify raw LZ4 or Oodle generically. The string probe prints a candidate run of
printable, NUL-terminated strings while skipping only short zero padding; this is a
format-research aid, not a full text-resource decoder. The text-pair probe
reports adjacent human-readable strings and key-like identifiers as
hypotheses; it does not decode the intervening binary records.
The record-field probe compares candidate short gaps and tests basic integer
field hypotheses against localized text lengths. `compare_xpps_variants.py`
compares up to 32 MiB of two resources at fixed offsets and reports byte-level
common-prefix and equal-window observations; it does not identify or extract
records, chunks, or decoded assets. `--stats-equal N` reports byte histograms
for the first N equal windows, including whether each is all zero-filled.
The PSARC validator checks all archive entries and block lengths one block at
a time, discarding decoded data instead of writing it to disk.
`classify_xpps_row_ranges.py` samples bounded prefixes of candidate in-file
ranges and reports entropy, bytes, and common container signatures; candidate
rows are hypotheses only, and no range is written or decoded.
`probe_xpps_small_index_runs.py` reports low-u16 sequences in a selected,
bounds-checked candidate row; these are index-like pattern leads only, not a
mesh decoder. `probe_xpps_mesh_batch_layouts.py` compares manually selected
index-like spans to preceding byte windows at candidate strides; it reports
length/alignment and optional i16x3 bounds, not proven vertex-buffer layouts.
`export_xpps_candidate_mesh.py` experimentally interprets one manually
selected candidate run as signed 16-bit xyz values plus u16 triangle indices.
It supports 6- or 8-byte vertex records (first six bytes treated as xyz) and
writes an OBJ only to the requested separate path. These choices are
unverified and the tool is not a general `.xpps` decoder. The D3D runtime can
preview a Wavefront OBJ with automatic centering and scale; without `--mesh`,
it draws the diagnostic cube.

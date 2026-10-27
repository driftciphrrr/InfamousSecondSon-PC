# Native PC project roadmap

This is a reverse-engineering and reimplementation plan, not a promise that the game can be
ported by changing a few emulator files. The supplied executable is PS4
machine code inside a SELF container; a PC build has to implement the behavior
and platform services itself or translate the executable. We are pursuing the
former as a native application and treating the existing emulator as a
separate project.

## Milestones

### Delivered foundation

- Created a separate Windows resource-inspector app. It reads a
  bounded local file prefix and displays raw header bytes plus printable text;
  it shows candidate dialogue/key adjacency and intervening raw bytes, and it
  does not alter or unpack the game dump. It now presents observed PSARC
  header fields and basic TOC/table/file bounds in the GUI.
- Built and ran the Direct3D diagnostic scene; the user confirmed the cube
  draws in the runtime window. This confirms the graphics bootstrap only; it
  contains no game assets.
- Extended the inspector to report raw KCAP candidate offset/count values and
  bounded 12-byte triples with file/prefix bounds checks. The field meanings
  remain unknown; Release build succeeds, but the GUI change has not been
  visually verified.
- Confirmed a repeated language-text resource layout and documented the still
  unknown binary index region. This is a research foothold, not yet a decoded
  renderer asset or playable game.

- **M1 mesh-rendering exit reached (2026-10-09).** The KCAP container,
  relocation table, and GCN draw records are decoded (see RESEARCH_NOTES).
  The native runtime loads `.xpps` files directly (`--xpps`) and renders the
  game's own meshes: Reggie's truck (body, doors, wheel) and Augustine are
  visually confirmed. 97,738 draw records / 23.7 M triangles decode with
  valid indices across 333 files.

### Next up

1. ~~Mesh-object placement~~ **done (2026-10-09)**: per-record
   scale/offset plus the root instance table; the runtime opens resources
   assembled (truck, city tiles `c17_i`, `a15`).
2. ~~Tile-to-world placement~~ **mostly done (2026-10-09)**: 146 Seattle
   tiles placed on the 100 m grid (`data/seaport_tile_layout.csv`); the
   runtime's `--world` mode stitches neighbourhoods and has a fly camera.
   Remaining: village tiles, off-grid tiles, edge cases.
3. ~~Textures~~ **albedo done (2026-10-09)**: T# decode, tiling index 13,
   material slot-1 binding, global texture index, native BC upload with
   mips. Next: normal/mask maps, alpha/decal blending, textured backdrop.
5. **Playable Delsin (2026-10-09)**: skin palette, weights, and rig
   section decoded; Delsin is controllable in the streamed city (WASD,
   run, jump, follow camera, ground following, procedural walk cycle).
   Wall collision with sliding and momentum added. Gaps in the layout
   filled with `tools/fill_tile_gaps.py` (c36, b71, b81).
6. **Rendering (2026-10-09)**: `runtime/renderer.cpp`, original shaders
   using the decoded textures: procedural sky with a sun disc and stars,
   4096² sun shadow map (PCF, alpha-tested foliage), normal maps (slot 3)
   in a cotangent frame, gloss from the mask (slot 4), sky/ground ambient,
   ACES tonemapping, distance fog, and four weather presets (keys 1-4).
   Next: textured backdrop, rain, the game's own weather/lighting data.
   Then game mechanics (traversal, combat, enemies), the game's animation clips.
7. **The game's own shaders (2026-10-09)**: goal is everything exactly as
   the original game; hand-made lighting and traversal are stand-ins.
   - Own GCN decoder and GCN→HLSL translator.
   - Material → shader object resolution, including imports from the
     core libraries.
   - Shader cache build step.
   - The runtime draws `c31` with the game's main-pass shaders into its
     5-target G-buffer (`--game-shaders`).
   Done since: probes, deferred lighting, exposure, sky, bloom, sun
   shadows, lights, traffic signals, and streaming world mode on the game
   shaders. Per-tile vertical offsets were added to the layout
   (2026-10-11, RESEARCH_NOTES "World mode on the game's shaders").
   G-buffer decals and the GreaterEqual depth test are done (2026-10-11,
   RESEARCH_NOTES "Decals and pass classes").
   The probe-ambient NaN is fixed (chunked tetrahedron matrices, 2026-10-11).
   Next: the forward-lit pass (glass,
   windows; 2-export materials); MRT5 of the 6-export materials; then the
   `world_seaport` LOD system (LO / LO_GROUP) beyond the stream radius.
4. ~~Streaming~~ **done (2026-10-09)**: `runtime/world_stream.cpp` loads
   tiles around the camera on a worker thread over a per-cell backdrop of
   the `world_seaport` low-detail city. Next: frustum culling, per-tile LOD.
4. Skeletons/animation for skinned characters; then Havok collision.

### 0. Housekeeping — in progress

- Updated the project terminology to “reverse-engineering research.”
- Extended the root `.gitignore` for native-project MSBuild intermediates;
  common `x64` and `Release` output folders are already ignored.
- The user verified that the D3D11 cube draws. The runtime Release build now
  succeeds with zero warnings/errors after disabling PDB generation to avoid
  the local `MSPDB140.DLL` mismatch.
- The workspace has no `.git` directory. Generated binaries/intermediates
  remain locally available, but tracked-file status cannot be verified and the
  source-only repository exit is not claimed.

### 0. Dump facts — in progress

- Inventory package files and record signatures/sizes.
- Identify executable wrappers, media formats, archive structure, and
  streaming metadata.
- Keep findings labeled as **observed**, **inferred**, or **unknown**.

### 1. Content map

- Validated all 43 local PSARC archives with a read-only, block-at-a-time
  validator; 39,342 entries decoded to their declared lengths, with data
  discarded in memory and no files extracted.
- Identified RIFF/WAVE entry prefixes and chunk fields in representative
  localized audio archives; the encoding itself remains unknown.
- Document `.xpps` header families and identify which resource categories they
  represent from local names and controlled runtime observations.
- Surveyed a candidate KCAP offset/count/12-byte grouping across all 1,621
  local resources. It is aligned and in-file everywhere, but 15 nonempty
  regions begin before `0xb4`; treat it strictly as an inspection hypothesis.
- Added per-family raw-word maps and bounded candidate-start fingerprints. In
  `a1.xpps`, the first nine adjacent row pairs satisfy a size/offset-like
  arithmetic relation; the relation is not general across the full file set.
  Candidate starts show varied entropy and prefixes; no known zlib, zstd, or
  LZ4 frame magic was found in the sampled files. No candidate payload has
  been decoded as a general format and no game mesh has yet been verified in
  the viewer.
- Added a bounded row-range classifier and compared two small family-8
  character/vehicle resources, a larger character resource, and the family-3
  seaport. Some candidate row runs are contiguous, but the broad filter also
  produces false positives and no sampled range has a recognized image or
  compression-frame signature. Row meanings and vertex/index formats remain
  unknown; M1's mesh-rendering exit is still open.
- Found repeated low-valued 16-bit sequences in row 10 of three family-8
  resources. Their values resemble compact triangle indices, including pairs
  of triangles, but the scan is heuristic and includes padding. Vertex
  positions and stream boundaries remain unverified.
- Experimentally interpreted one `undercover_van` row-10 sequence as 10
  signed-16x3 positions followed by 18 u16 indices. All six triangles have
  nonzero area under that interpretation, and a bounded tool exported an OBJ
  outside the dump. Added OBJ loading with auto-fit to the native D3D viewer;
  the build succeeds. User screenshots confirm three previews render and
  rotate, but they appear as thin/spiky abstract surfaces, not recognizable
  vehicles. This verifies the preview pipeline, not the format interpretation;
  M1's mesh-rendering exit remains open.
- Added `probe_xpps_mesh_batch_layouts.py` to compare manually selected
  index-like spans against preceding-byte stride hypotheses. In
  `undercover_van.xpps` row 10, the span at `+0x3c` has 10 distinct vertices
  and 18 indices; a 6-byte-per-vertex window ends exactly at the span and does
  not overlap earlier candidate indices. The span at `+0xcc` has 12 distinct
  vertices; a possible 8-byte stride window begins at `+0x6c`, after the prior
  span and its apparent padding. Exporter support for 6- and 8-byte records
  produced a second OBJ candidate with five nondegenerate triangles out of
  six. These local alignments are leads only; attributes, coordinate encoding,
  and batch boundaries are unverified, so they do not yet establish a game
  mesh.
- Scanned all 1,621 local `.xpps` files for family-8 row-10 low-u16 runs. A
  heuristic ranked 19 assets with qualifying runs; the largest was
  `augustine.xpps`, with a 519-value (173-triangle) candidate run and maximum
  index 50. A 51-record, six-byte i16x3 window fits immediately before it
  without overlapping the other selected spans. Exporting that hypothesis
  yields 123 nondegenerate triangles out of 173. It is now open in the viewer
  for user inspection; the silhouette/format interpretation is not yet
  confirmed, so M1 remains open.
- Compare weather/time variants of the world-resource families at bounded,
  fixed offsets; all matching windows measured so far are zero-filled, so
  those matches do not identify renderable data (`tools/compare_xpps_variants.py`).
- Identify the renderer-facing assets needed for a minimal scene viewer.
- Keep all game content local; repository contains tools and documentation only.

### 2. Native graphics spike

- Visually verify the existing standalone Windows Direct3D diagnostic scene.
- Add camera/input and asset streaming independently of the PS4 engine.
- Load one documented local resource type before attempting a full world.

### 3. Game systems

- Recreate input, camera, player movement, powers, combat, interaction,
  streaming, audio, UI, and save behavior as separately testable systems.
- Use observed gameplay behavior and local traces as the behavioral reference;
  do not copy code from the unreleased project.

### 4. Playable slice

- Set a first narrow target (for example, boot to player control in one small
  area), then expand only after the asset and runtime layers are understood.

## Current blockers

- The current workspace has no `.git` directory, so tracked-file status cannot
  be audited. The root ignore file excludes common build directories and now
  excludes the native project's MSBuild intermediate folders; local build
  outputs remain present for running the tools.

- No released source or reusable implementation from the video's author was
  found; the author describes the project as early and says reverse
  engineering remains part of the work.
- No plain PC-ready game source or assets are present in the workspace.
- The custom `.xpps` resource format and PS4 SELF executable contents are not
  decoded yet.
- The current workspace is an emulator fork, so it cannot serve as the native
  PC runtime without becoming a separate compatibility/emulation effort.

## Decision gate

The renderer bootstrap is generic scaffolding, not evidence of a port. Do not
represent it as game rendering until we can parse a real world resource and
identify the engine-facing data it contains. The next useful deliverable is a
local-only format map, followed by a native asset viewer—not a launcher that
still invokes the PS4 engine.

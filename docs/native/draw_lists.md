# The engine's draw lists: the native renderer's way in

The game draws almost everything through one function, the list draw at eboot 0x198670
(CUSA00223). Taking draws over there skips the Gnm command buffers, their decoding and the
per-draw recording that limits the emulator path (roadmap.md).

## The list draw (0x198670)

- Arguments: rdi = list, rsi = key mask.
- list +0x8 = context: +0x4dc0 = u64 sort keys, +0x4db8 = renderer records, 0x80 bytes
  each. list +0x18 / +0x1c = s32 range [begin, end) of the keys to draw.
- Consecutive keys that are equal under the mask form a group. For each group it writes the
  group's range back to list +0x18 / +0x1c and calls 0x448260(record +0x8, list). The record
  is named by the key's low 16 bits.
- 0x448260 is the one group draw for every list. With rbx = the renderer object (record +0x8)
  and list[0] = the draw context `dc` (dc +0x8 = the Gnm command buffer builder):
  0x11f3c0(dc, object); for each of the object's resources (object +0x10 → +0x88, 2-byte
  entries, count +0x90; table [object +0x8] +0xc0, 32-byte entries) 0x16eb0(dc +0x128, ...)
  binds them; 0x120230(dc, object +0xe0); if object +0xd4, the shared constants at dc +0xd080
  (0x110 bytes) go to dc +0xd168 (0x11be90 / 0x11bed0). Then it tail-calls the object's
  virtual +0x28 (object, list).

## Census (RTX 5060, 11-23, `INFAMOUS_DRAW_LIST_CENSUS=1`)

`src/core/draw_list_census.cpp` hooks the entry and only counts. Per frame, at 82.9 fps:

| caller (return address) | calls | entries | groups | what |
| --- | --- | --- | --- | --- |
| 0x44305c | 15 | 12.8k | 1107 | next to the shadow code; likely the local light shadow atlas |
| 0x1989ed | 5.6 | 5.0k | 303 | 0x198720, a scene pass's draw (via 0x19af30) |
| 0x442d3e | 5 | 3.1k | 183 | the sun cascades (0x442ba0) |
| 0x1988d3 | 19 | 2.3k | 196 | 0x198720 |
| 0x5974c7 | 1 | 263 | 12 | ? |
| 0x43d208, 0x1ef5d2 | 3 each | ~180 | ~6 | small passes |

- That's ~1800 groups and ~23k entries a frame, while the emulator records 5-8k draws.
  A group becomes several draws (sub-items, passes). Entries far outnumber draws, so many
  are instances or are culled in the renderer.
- 22-36k distinct renderer records are used per 10 s. Their objects belong to a few classes,
  by vtable: 0xd68648 and 0xd0fac8 (most entries), 0xcd8288, 0xcd8230, 0xd668c0 and 0xd78d40.

## Renderer classes (vtables in the eboot's read-only segment)

| vtable | +0x28 group draw | +0x30 emitter | most entries in the census |
| --- | --- | --- | --- |
| 0xd68648 | 0x43d330 | 0x43d590 | yes |
| 0xd78d40 | 0x597a60 | 0x43d590 | |
| 0xd0fac8 | 0x1a1560 | 0x1a2030 | yes |
| 0xcd8288 | 0x1a4450 | 0x1a2030 | |
| 0xcd8230 | 0x1a4080 | 0x1a2030 | |
| 0xd668c0 | 0x419590 | 0x1a2030 | |

All share +0x18 = 0x447070 and +0x20 = 0x447e00. A group draw sets the class's state, then
calls the common 0x4484d0. For example, 0x43d330 sets a depth bias from (list[1] → [0] +0x578)
+0x90 / +0x94, the cascade's (-100, -1000), through 0x627350 / 0x6273c0. 0x4484d0 sets
stencil and other state and calls the object's +0x30, one of **two emitters**.

## The emitters: one draw per entry

0x43d590 and 0x1a2030 loop over the group's entries. For each key (keys at context +0x4dc0)
they read the 0x80-byte record that the key's low 16 bits name (records at context +0x4db8):

- +0x08: the renderer object (the class above)
- +0x10: the draw item (mesh part). +0x8 = its constant data, +0x54 = a count, +0x58 / +0x68
  = index buffer address and index count (0x43d480 draws with them through 0x623c60)
- +0x18: material reference → [+0]: material (+0x18 = pass count, 0 = skip). [+8] is
  compared with the last one: 0x448640 binds the material (shaders, resources) only when
  it changes
- +0x40..+0x7f: a 4x4 matrix, the instance transform

Per-object constants go through 0x61e260, resources through 0x16b70 / 0x16aa0 (on dc +0x128).
The Gnm library calls are the statically linked functions at 0x61e000-0x636000:
0x6250b0, 0x623740 (4: the primitive type?), 0x624f80, 0x623c60 (draw index: count, address),
0x6270e0, 0x627350 / 0x6273c0 (polygon offset).

So each entry carries what a batched native draw needs: a transform, a mesh part with its
index buffer, and a material that changes rarely within a group. A native path at the
emitters (or at the list draw) can put the transforms of a whole group in one buffer,
read by draw or instance index, and draw a group with one indirect or instanced call per
mesh part. That removes the game's Gnm writes, the PM4 decoding and the per-draw recording.

## Programs, materials and mesh parts (11-23)

**Program** (renderer object +0x10), bound once a group by 0x11f3c0(dc, object). Checked live
(census program dumps):

| offset | what | bound by |
| --- | --- | --- |
| +0x30 | the fetch shader's GCN code itself (`s_load_dwordx4` the V#s, `buffer_load_format`, `s_setpc_b64` back); empty (`s_waitcnt; s_setpc`) when there are no vertex inputs | 0x165b0 |
| +0x38 | Gnmx VsShader: dword 0 common data, dwords 2/3 = SPI_SHADER_PGM_LO/HI (code = lo << 8, followed by the binary's `OrbShdr` info), dword 4/5 = RSRC1/RSRC2, then the out config | 0x165b0 |
| +0x40 | Gnmx PsShader, the same layout | 0x16690 (with object +0x50) |
| +0x48 | the VS input table (header 0x0200000c / 0x02000010, then 0xff for unused slots) | 0x165b0 |

0x11f3c0 then sets a context register 0xa003 from bit 0x40 of the PS struct's +0x30 word
(0x6221a0), and marks all of the binder's dirty flags.

**Object constants**: 0x120230(dc, object +0xe0) copies a block (dword count at +0xc, data at
+0x10) to dc +0xda18. The emitter reads it from there.

**Material** (record +0x18 → [+8]), bound by 0x448640(object, dc, material) when it changes.
Resources only, no shaders. material +0x28 → a resource block:
- its first 16 bytes are a V#, bound when its address is non-zero to slot 13 of stages 1 and 2
  (0x169d0);
- object +0x70: 4-byte entries {slot, stage, index}, count +0x80. Each binds the 16-byte V# at
  block + 0x20 + object[+0x84] * 32 + index * 16 (0x16eb0);
- object +0x2c: 4-byte entries {slot, stage, index}, count +0x6c. Each binds the 32-byte T# at
  block + 0x20 + index * 32 (0x16d10).

0x27530 maps the stage byte to a Gnm shader stage. All of these act on the resource binder
at dc +0x128.

**Mesh part** (record +0x10), drawn by 0x43d480:
- +0x08: its constant data (0x61e260 builds a constant buffer from it)
- +0x58 / +0x68: index buffer address and index count → 0x623c60 (draw index)
- +0x60 / +0x6c: the vertex buffer V# array and its count → 0x16aa0(binder, 2, 0, count, V#s)

So the full description of a native draw is known: shaders by code address (the same binaries
the emulator translates, so its SPIR-V and pipelines can be reused), vertex V#s and index
buffer from the mesh part, textures and buffers from the material block, constants from the
object, mesh part and record transform.

## Constants (11-23)

The draw context keeps constant blocks: a data area, then a pointer, a V# and a dirty word.
0x11f3c0 marks ten of them dirty (flags at dc +0xd181, +0xd2e9, +0xd389, +0xd459, +0xd7a9,
+0xd839, +0xd881, +0xd939, +0xd989, +0xda11). For a dirty block:

- 0x11be90(block pointer, dc, size) takes `size` bytes (rounded up to 16) out of the Gnm
  command buffer itself (0x626150, embedded data), copies the block into them, and builds a
  constant buffer V# over them (0x61e330). The emulator sees these as the thousands of small
  CPU-written buffers it copies every frame.
- 0x11bed0(block V#, stage, slot, dc) binds that V# through the resource binder
  (0x169d0 on dc +0x128). The emitter binds each block to stages 2 and 1.

Blocks seen so far:

| block (dc +) | size | written by | when |
| --- | --- | --- | --- |
| 0xd080 → V# at 0xd168 | 0xe8 | 0x448260 | per group: the pass's shared constants |
| 0xd190 → 0xd2d0 | 0x140 | 0x11c890 | per entry: the object's matrices (below); slot = the global at 0xe15c40 (set at run time) |
| 0xd2f0 → 0xd370 | 0x80 | 0x11cde0 | per entry, from the same transform; not decoded |
| 0xda18 | object +0xe0's dword count × 4 | 0x120230 | per group: the object's own constants |

`0x61e260(V#, base, stride, count)` is the Gnm helper that builds a buffer V#. The emitter
uses it on the mesh part's +0x8 data with stride 0x30 and count +0x54 - 1 (3x4 matrices: the
skinning bones, presumably), bound at the slot in object +0x120.

**The per-entry block (0x140 bytes at dc +0xd190).** 0x11c890(world, previous, view-projection,
material, 0, 0xffff, flags = object +0x118, block) writes the parts the object's flags ask for.
It compares each part with what the block held and sets the dirty byte at block +0x158 only
on a change:

| flag bit | offset | contents |
| --- | --- | --- |
| 0x01 | +0x00 | world: the record's +0x40 transform, rows xyz with the fourth column zeroed, last row w = 1. When object +0x21 bit 4 is set, a fixed matrix from rodata instead. |
| 0x80 | +0x40 | the second argument, the same way (the emitter passes zeros) |
| 0x02 | +0x80 | normal matrix: the world's rows normalised (rsqrt of their lengths), 3 rows |
| 0x04 | +0xb0 | world × view-projection |
| 0x08 | +0xf0 | the fifth argument (null from this emitter) |

The view-projection is copied from the pass context ([list +0x8] → [0]) at the emitter's
start: +0x200, or +0x430 when object +0x21 bit 2 is set. The research notes identify +0x430
as the shadow cascade's projection. Its translation row is taken relative to the camera
position at +0x420, so world matrices are camera-relative.

So a native path can build the same constants for a whole group into one buffer at once:
per entry, the selected matrices from the record's transform and the pass's view-projection.
Per group come the object's block (+0xe0) and the shared block (dc +0xd080). That replaces
~2 embedded constant copies per draw with one upload per group.

## The resource binder: slots to user data (11-23)

dc +0x128 is the game's resource binder. It works like Sony's Gnmx lightweight constant
update engine: each shader comes with an offset table that says, slot by slot, where in the
shader's user data a resource goes.

- **Per-stage state.** binder +0xc180 + stage × 8 points to the bound shader's offset table,
  and binder +0x90 + stage × 0x1800 is that stage's staging table (up to 1536 dwords). Stage
  2 = VS and 1 = PS: 0x165b0 stores the VS table (program +0x48) at +0xc190, and 0x16690
  stores the PS table (object +0x50) at +0xc188.
- **Offset table** (u16 entries):

  | offset | contents | set by |
  | --- | --- | --- |
  | +0x00 | flat table size in dwords; byte +3 = stage (the dumped VS tables: 12 dwords, stage 2) | |
  | +0x22 | resource slots: textures (32-byte T#, 0x16d10) and buffers (16-byte V#, 0x16b70) | |
  | +0xc2 | read/write buffer slots (0x16eb0) | |
  | +0xe2 | constant buffer slots (0x169d0) | |
  | +0x10a | vertex buffer slots (0x16aa0) | |

- **An entry** is 0xffff when the shader doesn't use the slot. With bit 15 set (0x8000) the
  descriptor goes straight into the stage's user SGPRs at register `entry & 0x3fff` (0x626520,
  set user data). Otherwise it is written into the staging table at dword `entry & 0x3fff`,
  and the stage is marked dirty (binder +0xc1d0 + stage).
- **Commit** (0x14ad0, called right before each draw): for each dirty stage, the staging
  table is copied into memory taken from the command buffer (0x123d0, then memcpy), and its
  address goes into the shader's table pointer SGPRs (0x626400, set pointer user data). The
  fetch shader address and the vertex buffer table are set the same way (binder +0xc130,
  +0xc168).

What this means for a native draw. The translated shaders read their resources from the
user SGPRs and from the tables those SGPRs point at, as on the PS4. A native path must give
them the same user data. Two ways:

1. Let the game's binder run (it is CPU bookkeeping) and take its result at the commit,
   instead of the Gnm packets it writes: per stage, the direct SGPR values and the flat
   table. The draw then goes to the rasterizer with the emulator's pipeline for those
   shaders, with no PM4 written or decoded.
2. Build the user data from the offset tables directly, for a whole group at once. This
   is needed for batching: one draw reads per-entry data by instance index, which the
   game's shaders don't do, so it needs its own shaders or a shader patch.

Way 1 is the smaller first step: it keeps the game's shaders and constants exactly, and
skips the Gnm writing and PM4 decoding for every draw it covers.

## Native draws, step 1: capture and match (11-23)

`INFAMOUS_NATIVE_DRAWS=1` (`src/core/native_draws.cpp`) hooks the emitters' instanced draw
0x43d480(object, dc, instance data, instance count, mesh part). It builds a V# over the
instance data (0x48 bytes an instance), sets the instance count (0x6250b0), the vertex
buffers, a triangle list, commits the binder and draws (0x623c60). So the game already
instances what it can.

Each call is captured: the VS and PS code addresses (program +0x38 / +0x40), the index
buffer and count, the instance count, and the command buffer's write pointer (dc +0x18) as
where its packets begin. The GPU command thread, at each DRAW_INDEX_2 it decodes, takes the
capture its packet follows (within 8 KB) and compares the two. RTX 5060, 80 s, in play, per
10 s:

- 3.0-3.8M draws captured. That's ~4.5k a frame, ~60% of the 6-8k indexed draws decoded.
- **99.4-99.6% matched a decoded draw exactly**: index buffer, index count, instances, VS
  and PS.
- 17-51 differed (instances or shaders, about half each). 0.3-0.5% were never matched
  (dropped after 65536 newer ones). 0.1-0.2M decoded draws had another index buffer than the
  capture before them: those are draws from other paths.

So a draw taken above Gnm can be tied to its place in the command stream, and its capture
describes it.

Step 2 is to issue the captured draws instead of the game's packets. That still needs:
- the user data at the commit (0x14ad0): the binder's direct SGPR values and flat tables per
  stage, as above;
- the state the game sets before the group: render target, depth, blend and viewport. That
  can stay in the stream, as only the per-draw packets are replaced;
- an entry point in the rasterizer that takes a draw with its user SGPRs given, not read
  from the Liverpool registers;
- in the stream, one marker packet per captured draw (in place of its user data, index
  buffer and draw packets) that hands the capture to the rasterizer in order.

## Native draws, step 2: drawn from the capture (11-23, built, not yet checked in game)

`INFAMOUS_NATIVE_DRAWS=2`. A second hook, after 0x43d480's draw call (0x43d562), takes the
packets the call wrote ([dc +0x18 at entry, cb +0x10 now)). If they are contiguous and only
register sets, index setup, embedded-data NOPs, the binder's shader prefetches (DMA_DATA,
from 0x623630) and a last DRAW_INDEX_2, the non-NOP packets move into the capture. The range
then becomes one NOP whose first data dword is the marker (0x4e445257). The embedded
constants stay in place, as the V#s point at them. At the marker, the GPU command thread runs
the capture's packets as a nested indirect buffer (CE/DE counters kept). With
`INFAMOUS_AB=native_draws` step 2 is off in every other window.

Fixes from the first runs, each of which took no draws:
- every draw carries the commit's DMA_DATA shader prefetch, now taken;
- the call's first packet is embedded data (a NOP), so the marker can't be a NOP laid over
  the whole range. Each packet taken is now hidden as a NOP of its own length, and the
  draw's packet is the marker, keyed by its address;
- HLE sceGnmDrawIndex writes DRAW_INDEX_2 and a 4-dword trailing NOP, so the check stops at
  the draw and leaves what follows in the stream.

Not yet seen working in game.

## Native draws, step 3: a structured draw (11-23, built, not checked in game)

The capture is now a `NativeDraw`, not packets: the register writes in order (SH user data and
shader registers, context and uconfig registers), index type, instances, index base and size,
and the DRAW_INDEX_2 parameters. The commit's shader prefetch (DMA_DATA to 0x3022c, which the
decoder skips) is dropped; any other DMA leaves the draw as the game wrote it. At the marker,
the GPU command thread applies the writes through `Liverpool::Apply*`, the handlers the
decoder's own SET_*_REG, INDEX_* and DRAW_INDEX_2 cases now call, then draws. Nothing about
the draw is decoded from PM4 any more.

## Native draws, step 4a: the draw from the engine's data, checked field by field (11-23, built)

Skipping the game's Gnm calls needs every field built from engine data to be proven equal to
what the call writes. With `INFAMOUS_NATIVE_DRAWS=2`, 0x43d480's entry now builds, from the
program's Gnmx structs, the mesh part and the arguments:

- VS: SPI_SHADER_PGM_LO/HI_VS, RSRC1/2 (struct words 2-5), SPI_VS_OUT_CONFIG, SPI_SHADER_POS_FORMAT, PA_CL_VS_OUT_CNTL (words 6-8);
- PS: SPI_SHADER_PGM_LO/HI_PS, RSRC1/2, SPI_SHADER_Z_FORMAT, SPI_SHADER_COL_FORMAT, SPI_PS_INPUT_ENA/ADDR, SPI_PS_IN_CONTROL, SPI_BARYC_CNTL, DB_SHADER_CONTROL, CB_SHADER_MASK (words 2-13; the Gnmx PsStageRegisters order, not yet confirmed past word 7);
- VGT_PRIMITIVE_TYPE = 4 (0x623740(cb, 4)), the instance count, the index buffer and count.

At the end, each field is compared with what the call's packets wrote, and logged every 10 s
as equal / different / not written by the call. A shader register is only written on a
group's first draw, when the binder's commit finds it dirty. A field that is always equal
when written can be built from engine data; one that differs shows a wrong assumption (word
order, or the emulator's shader patching).

## Native draws, step 4b: the user data model, checked (11-23, built)

The commit 0x14ad0 is Gnmx's lightweight constant update engine for every stage (stages 4, 3,
6, … in turn, then the shaders, the fetch shader and the vertex table). Per stage, from its
offset table `map` (binder +0xc180 + stage × 8):

- the staging table (binder +0x90 + stage × 0x1800, `map[0]` dwords) is copied to new memory
  (0x123d0, then memcpy);
- its address goes to the user SGPR pair `map[+7]` (0x626400(cb, stage, sgpr, address));
- base + u16 dword offset goes to the pairs `map[+8]`, `+9`, `+0xa`, `+0xb`, with the offsets
  at `+0x16`, `+0x1a`, `+0x1c`, `+0x1e`. 0xff means none;
- `map[+0xd]` / `+0xe` get binder +0xc0f0 / +0xc110 (stage 4; +0xc0ec / +0xc10c for stage 3)
  as user data directly (0x626520).

With `INFAMOUS_NATIVE_DRAWS=2`, each taken draw checks this model for VS (stage 2, user data
from SH 0x4c) and PS (stage 1, 0x0c): the table pointer written, the table's memory equal to
the binder's staging, and the pointers into it equal to base + offset. Logged every 10 s.

## Native draws, step 4c: the call writes into a ring, not the game's command buffer (11-23, built)

`INFAMOUS_NATIVE_DRAWS=3`. For each call to 0x43d480 the Gnm command buffer is pointed at a
64 KB window of a 96 MB guest direct-memory ring: one 8 MB slot per game render thread, a slot
reused at most every 4 frames. The call's packets, embedded constants (0x120280: the object's
block, slot 12 of VS and PS) and the binder's tables land there. At the end the command buffer
is put back and gets one 5-dword marker: the native draw's, or a raw one naming the window's
packets. The decoder runs those as an indirect buffer, keeping the CE/DE counters. The
redirect is guarded:
- only when the binder writes to the same command buffer and the marker fits;
- the write pointer must stay in the window, or mode 3 turns itself off (logged as critical);
- if data was taken from the window's end, the whole window stays reserved and the packets run
  as written.

What 4c doesn't do: the game's Gnm and binder code still runs, writing into the ring, and only
the game's command buffer is spared. Building the user data without that code still needs the
rest of the commit decoded: the VS fetch shader and vertex table (binder +0xc0c8 / +0xc0d0,
0x639450, 0x61e330, slot map +0x108), and the ES/GS and LS/HS paths.

**First `=2` run (11-23): crashed** ~50 frames into the first window that took draws, aborting
in shader translation (`EmitGetAttribute`, a PS variant never seen before). The cause found:
waiting native draws were evicted by marker address once 65536 were stored. Command buffer
memory comes round every few frames, so an old entry's address could name a newer draw still
waiting, which was then erased. Its marker found nothing, and with its packets hidden its
state (a PS change, the interpolant count) was lost, so later draws ran with stale state.
Eviction now checks a sequence number, as the step 1 captures do. Not yet rerun.

**Second `=2` run (11-23): works, but slow.** No crash. In 10 s, 1.74M draws became markers
and every marker found its draw. Every field 4a builds from engine data equalled what the call
wrote whenever the call wrote it (2 of 1.7M differed). The VS/PS offset tables have no flat
table (byte +7 = 0xff), so 4b had nothing to check for them. But fps fell to 35-46 in the
windows with native draws, against 79 without. Each draw took the shared lock several times,
on every game render thread and on the GPU command thread, and ran the step 1, 4a and 4b
checks. Now:
- the checks run only with `INFAMOUS_NATIVE_DRAWS_CHECK=1`;
- the marker carries the native draw's address (draw packet dwords 2-3; ring marker dwords
  2-3), so no shared table or lock is needed: the GPU command thread takes the draw from the
  marker and frees it;
- counters are atomics.

**Third `=2` run (11-23): fps fixed, then a crash.** With native draws 76.2 / 74.7 fps against
77.7 / 76.3 without: the overhead is gone. About a minute in, the GPU command thread hit a
type 0 packet (garbage). The marker carried a heap pointer that the GPU command thread freed
once it made the draw. A command buffer run twice then followed a freed pointer.

Now nothing lives outside the command buffer. Each packet taken becomes a NOP tagged in its
header's reserved bits 2-7 (bit 7 hidden, bits 3-6 its kind); its body stays in place,
the DRAW_INDEX_2 included. The marker is the draw's trailing NOP (HLE sceGnmDrawIndex always
writes one): MarkerMagic, then the address the call's packets begin at. At the marker the
GPU command thread walks from there, applies the tagged packets and draws
(`Liverpool::MakeNativeDraw`). A command buffer run twice draws twice, and no draw allocates
anything. In mode 3 the window's packets are tagged the same way, and the marker names the
window. Not yet rerun.

**Fourth `=2` run (11-23): crashed early** in the first window with native draws: the decoder
read a type 1 header (`Wrong PM4 type 1`), so the stream was read out of step somewhere. Not
explained yet. Command buffers aren't copied at submit (shouldCopyGPUBuffers is off), and the
trailing NOP is 4 dwords as assumed. Added for the next run:
- a marker's packets must start before it and within 48 KB (outside the step 4c ring), or the
  draw is skipped and logged;
- a type 0 or 1 header with native draws on logs its address, offset and the 16 dwords before
  it.

**Fifth `=2` run (11-23): 150 s, no crash.** ~2.6-2.8M draws a window became markers and as
many were made; the guard never fired and no bad header was logged. Fps with native draws
equalled fps without (72.6-78.7 against 70.8-75.9). The fourth run's crash didn't come back,
so its cause is still unknown and may be intermittent. The log lines above stay in to catch it.

Step 4c (`=3`) is still unrun. Its window is reused after 4 frames, so a command buffer run
again after that would read other packets: mode 3 isn't safe for command buffers the game
keeps and runs again. Check `=2` first (it covers steps 2, 3, 4a
and 4b), and `=3` only once that is clean. The ring takes 96 MB of the game's direct memory
(logged with the total), so watch for the game's own allocations failing.

**Later**: produce the user data. That means copying the staging into guest memory the GPU
can read (the game takes it from its command buffer) and writing the pointers from the model,
for the stages this check confirms. Then 0x43d480 can return without calling Gnm. The direct SGPR values and flat tables come from the binder's
offset tables and the bound resources (material block, mesh part V#s, the constant blocks).
The constant blocks need guest memory the GPU can read, as the game takes them from its
command buffer. Then 0x43d480 can return without calling Gnm at all.

## Next

1. The rest of the constants: the 0x80 block (0x11cde0), and the slot numbers the globals
   hold (read them live).
2. A first native draw path, by way 1 above: hook the binder's commit (0x14ad0) and the draw
   (0x623c60) for the sun cascades (0x442d3e, through 0x43d330 → 0x43d590, depth-only), and
   give each draw to the rasterizer directly, with the game's command buffer left without
   it. Compare with the game's own draws (`INFAMOUS_AB`).

# Toward a native renderer: where the time goes

The plan is to grow a custom renderer inside the emulator one section at a time, with the
emulator's path kept as the fallback. Each step should go after what actually costs frame time,
so this note records what the measurements say before any section is taken over.

## What a replaced pass already skips

`Rasterizer::DrawNow` calls `RunHostPass` before `PrepareRenderState`, `BindResources` and
`BeginRendering`. A replaced draw already skips the costly part of the emulator's draw path. It
still pays for `FilterDraw`, a missed repeat-draw try, the pipeline lookup, and the host pass's
own texture-cache lookups and render-pass break. Taking over a short chain of one-draw passes,
such as the sun shafts (P454-P457), would save a few microseconds a frame. That is not worth a
section of its own.

## What the logs say

The stall totals in the `Perf:` lines are summed over all threads. To find the limit, read them
together with the per-thread CPU line and the page-fault line.

**RX 9070, 11-16 (`Downloads/logs`), a 10 s stretch at 80 fps, 5600 draws a frame:**

- DrawRecorder 98% of a core, CommandRecorder 93%. The GPU command thread was 12% busy and the
  host GPU 54% busy, and the host GPU was not the limit. **The draw recording thread is.**
- The game's main thread spent 68% of its time in page faults while using 33% of a core, so most
  of that time it was blocked. There were 143 write faults a frame at about 74 us each, ~10 ms of a
  12.5 ms frame. Buffer tracking accounts for only ~12 us of each fault. The rest was not timed
  until the `fault ahead` stall was added (the 64 KB heap-block and read-ahead opens).
- The hot fault blocks lie at `0x2edb10000`-`0x2edbe0000`, outside the heap that already opens by
  block, and the heap blocks themselves fault about once a frame each.
- 14700 small CPU-written buffers a frame were copied as rewritten.

**A tester's machine, 11-10, older build, ~52 fps:** the DrawRecorder was at 94% too, and the
host GPU (16 ms a frame) was the limit in some stretches.

## What follows from it

On a fast GPU the frame is limited by the CPU side of emulating the GPU: recording ~5000 draws
and keeping CPU-written memory coherent. Shader work is not the limit. Native shaders help only
where the GPU is the limit, and only for heavy passes.

So the order is:

1. **Measure the draw recorder** (`INFAMOUS_REPEAT_TIMING=1`) and the fault handler (the new
   `fault ahead` stall), so the next change goes after the largest part.
2. **Own the data the game rewrites every frame.** Open the hot fault region the way the heap
   is opened, or read it where it is known to be fresh, without tracking its pages. This also
   ends the game thread's waits for the draw recorder's lock.
3. **Cut the per-draw recording cost**, and own the high-draw stretches (the scene P451 with
   2845 draws, the transparents P459-P460, the shadow atlas) once it is the largest cost left.
4. **Native shaders for the heavy GPU passes**, for GPUs where the host GPU is the limit. Rank
   them by per-hash GPU timing (`INFAMOUS_GPU_PROFILE`).

## Why draws don't batch (RTX 5060, 11-17)

At 90 fps and 8500 draws a frame, the draw recorder spends ~1.2-1.5 us on each of ~8000 repeat
draws, about half of it rebinding resources. Multi-draw merged none of them:

- Of 8151 repeat draws a frame, only 63 recorded no descriptors or push constants. Every other
  draw brings its own constant buffers (the game's per-object user data), so no two in a row
  differ only in their index range.
- The commands that ended the GPU command thread's runs were descriptor-set writes and binds
  (~58%) and push constants (~18%) before the draw, and vertex-buffer binds after one. Recording
  the index bind later would let at most those 63 merge, so it wasn't kept.

Batching therefore needs per-draw data the GPU can look up by draw index: the objects' constants
in one buffer, read through the draw's index instead of bound per draw. That is the scene
ownership step (3), and it can't be had by reordering the emulator's commands. Within the
current path, the lever is the per-draw rebind cost.

## Measuring

- The periodic `Perf:` lines in the log: fps, how busy the GPU thread is and on what, and whether
  the host GPU is the limit.
- `INFAMOUS_GPU_PROFILE`: GPU time per shader hash.
- `INFAMOUS_REPEAT_TIMING=1`: the draw recorder's time by part ("Repeat timing per frame").
- The `Readbacks:` lines: which memory the game waits for.

## Ceilings of native passes (RTX 5060, 11-22)

Before taking a pass over, its draws were removed in every other 10 s window of an unattended
run (the game reaches play on its own), to see the most a native version could save:

- **Sun shadow casters** (`INFAMOUS_AB=shadow_casters`, `src/core/native_shadows.cpp`). In
  CUSA00223 the cascades go through 0x442ba0, which draws its casters with the general list
  draw 0x198670 (return address 0x442d3e); the 0x43c490 / 0x198bc0 path in RESEARCH_NOTES
  doesn't run. Skipped at the game's call: ~1000 fewer draws a frame, 101.1 fps with them vs
  102.2 without (8/9 windows).
- **Scene pass P451** (ps 0x6353e48b, dropped on the GPU command thread before the draw pipe;
  a throwaway change, not kept): ~200 draws a frame in that scene, 94.0 fps with them vs 91.1
  without (8/9 windows).

Neither moved the frame rate beyond noise, and the draw recording thread stayed ~92-95% busy
either way, with the game's main thread at 80-88%. So fps is not set by how many draws are
recorded right now: taking passes over natively for speed alone doesn't pay until the cause of
that fixed load is found (what the recording thread is busy with when it has fewer draws, and
the game main thread's waits: 19% on particle compute labels, 15% on the frame before).

## Particle compute labels (RTX 5060, 11-23)

The particle read (0x3edef0) and the collision join (0x3ee470) wait at the start of each frame
for the previous frame's particle compute context (eboot+0x7d3cf10, WaitForLast 0x1695e0). With
`INFAMOUS_AB=particle_label_early` (`src/core/game_waits.cpp`, unsafe: the label is made the moment
the GPU command thread decodes it, not when the draw recording thread gets there), 8 paired 10 s
windows of an unattended run:

- fps: 86.4 with the early label against 85.3 without, 4 windows each way. Noise.
- The game's main thread waited on particle labels 9-15% of the time with it against 10-23%
  without, but the wait for the frame before rose to 0.5-25% (avg ~10%) from 0-9% (avg ~2%).
  Both waits together: ~21% against ~19%.

The time the labels saved went into the frame wait: the game runs ahead and meets the draw
recording thread again one wait later. So the particle work and its labels are not what holds
the frame. Moving the particle compute off the draw pipe (an early label, a priority lane or a
compute queue of its own) won't pay while that thread is ~95% busy. The next step is that
thread's own cost: dispatch recording, ~1.0-1.17 ms of each label's lag on 11-22.

## The game's memory in place: first findings (RTX 5060, 11-23)

**Import.** `VK_EXT_external_memory_host` is offered, with host pointers aligned to 4 KB.
The backing view (AddressSpace's file mapping at 0x10000000000) imports as `HostAllocation`.
It is offered as types HostVisible|HostCoherent, with or without HostCached: 64 MB took 29 ms
and 1 GB took 294 ms (56 ms to free), and a buffer binds over it. The game's own addresses
don't import (ErrorOutOfDeviceMemory: their pages are kept protected), and nor does
`HostMappedForeignMemory`. Direct, flexible and pooled memory all have pages in the backing,
so the GPU can read a game range through the backing at its physical offset, while the game
writes it at its own address. A binding needs one contiguous physical piece. The probe is
`INFAMOUS_HOST_IMPORT_PROBE=1` (`src/render/vulkan/vk_host_import.cpp`).

**Where the write faults are now.** `INFAMOUS_AB=hot_region_open` (`page_manager.cpp`, unsafe)
left 0x2edb10000-0x2edbe0000 unprotected in every other window: 88-165 write faults a frame
with it and 92-132 without, so that region no longer takes them. The game's ~95 write faults a
frame are spread over 500-900 64 KB blocks a period. The most are at 0x2ed030000-0x2ed110000
(~16 a frame over 5 blocks), then the two particle arena halves (0x26d7b0000.., 0x26f5b0000..)
and 0x248xxxxxx, about 1 a frame each. Game:Main spends 9-27% of its time in faults.
No single region is worth taking over alone. Putting memory in place pays only if it covers
the game's dynamic memory broadly, and a ceiling for that means leaving write protection off
everywhere in a window.

**No ceiling from leaving all memory unprotected.** A probe that left all game memory
unprotected in every other window lost the device 2.5 s into its first window in play: the GPU
read a stale copy of memory holding addresses and faulted at 0x202b29970, in no buffer arena.
Stale GPU copies can't stand in for "in place" across the board, so the probe was removed.
The payoff has to be measured with the memory actually used in place, starting with ranges
the GPU only reads.

**Binding the game's rewritten memory in place is slower (11-23).** First the hazard was
checked (`INFAMOUS_IN_PLACE_HAZARD=1`): in play, 99.9%+ of sampled stream copies still held the
copied bytes once the host GPU had finished with them, so the GPU would have read the same
data. Then `INFAMOUS_IN_PLACE=1` (`src/render/buffer_cache/in_place_memory.cpp`) bound those
ranges (the game's constants and per-draw data, ~8-10k bindings a frame) from the imported
backing view instead of copying them into the stream buffer. Over 2 paired windows: **48-49 fps
in place against 79-108 copied**, with 31-33 frames over 25 ms against 0-7. Importing cost
~25 ms per 32 MB chunk (24 chunks, 768 MB pinned). The run then lost the device 9 s into an
in-place window, faulting at 0x20099dxxx in no buffer, and the cause wasn't found.

The data every shader invocation reads can't live in system memory: the GPU reads it over
PCIe. The per-draw copy into device-local memory is the cheap part. Unified memory as the PS4
has it isn't available on a discrete GPU, so the memory track ends here. The faults it was
meant to remove are diffuse (above), and their cost stays a CPU-side tracking question.

## What holds the frame on the RTX 5060 (11-23)

The `Perf:` lines' own verdict, in play (the windows after loading) in today's runs:

- census run: host GPU busy 8.8-12.4 ms a frame at 71-90 fps, **the limit in 75-100% of
  frames** (busy 80-92% of the time)
- hot region run: 8.3-10.1 ms, the limit in 0-98% (mostly over 50%)
- recorder spin run (nothing spun): 7.9-12.3 ms, the limit in 100% of frames from the third
  window on

That explains every null result today and on 11-22. Removing draws (shadow casters, P451),
early particle labels and the hot region all took CPU-side work away, and the frame was held
by the host GPU's own work. The 11-16 finding that the draw recording thread is the limit
came from an RX 9070, where the GPU was 54% busy. On a slower GPU the order flips.

So, for GPUs like the RTX 5060, native shaders for the costliest passes come first (step 4
above), ranked by `INFAMOUS_GPU_PROFILE`. The draw-list path (draw_lists.md) is groundwork:
it removes the game's Gnm writing and the PM4 decoding, but not GPU work, so it raises fps
only on machines where the CPU side is the limit. Its fps gain also needs batching, which
needs per-instance shaders.

## GPU profile, RTX 5060 (11-23, `INFAMOUS_GPU_PROFILE=1`)

The profiler halves fps (37-40), so read these as shares. Per frame, over ~390 frames per
window: **draws 5.2 ms (~7500), dispatches 0.5 ms (~700), and 5.3 ms between them** (barriers
~9 us each, render pass changes, copies). Shader work itself is about half of the GPU's time.
The costliest entries:

| shader | ms a frame | count | each | before each | what |
| --- | --- | --- | --- | --- | --- |
| cs 0xc73c37c1 | 1.39 | 14.7 | 1.1 us | 93 us (12 copies) | the time is the copies before it, not the shader |
| ps 0x1318ddd4 | 1.22 | 2220 | 0.5 us | | shadow depth (P402-P437): the count is the cost |
| ps 0xfa2ea78e | 0.84 | 21 | 21 us | 19 us (pass end/begin, layout change) | full-screen colour fills, already a host pass |
| ps 0xbb06bcb3 | 0.63 | 9 | 4.7 us | 63 us | |
| ps 0x6353e48b | 0.58 | 1062 | 0.3 us | | the scene pass P451 |
| ps 0x9dc08a71 | 0.33 | 2 | 128 us | 39 us | after the shadow passes |
| cs 0xa16fa93a | 0.33 | 9 | 0.9 us | 36 us | |
| ps 0x24dad4be | 0.29 | 1 | 282 us | | one full-screen pass |
| cs 0xce1675e0 | 0.19 | 1 | 188 us | | tiled lighting, already a host pass |

So the heavy single shaders are small (0x24dad4be 0.28 ms, 0x9dc08a71 0.26 ms, lighting
0.19 ms). A native rewrite of all of them would save well under a millisecond. The larger
costs are what the emulator puts around the work: the 12 copies before each 0xc73c37c1
dispatch (~1.4 ms), barriers and render-pass breaks (5.3 ms between work in all), and ~3300
tiny draws (shadow depth and scene, ~1.8 ms), whose GPU cost is per draw. Batching those draws
(draw_lists.md) cuts GPU time as well as CPU time.

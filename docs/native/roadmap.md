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

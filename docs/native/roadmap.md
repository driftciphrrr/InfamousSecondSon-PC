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

## A tester's gameplay log (11-11, `infamous logs-20261111T112309Z-1-001`)

A typical 10 s period at about 52 fps had 4200 draws and 430 dispatches a frame:

- The GPU thread (draw recorder) was 93-100% busy. Of its 10 s:
  - page faults: 5.0 s (45668 of them)
  - pipe drain: 4.5 s
  - readback waits: 2.0 s
  - buffer fault handling: 1.5 s
  - page protection changes: 1.0 s
- 10183 small CPU-written buffers were copied a frame as rewritten.
- The host GPU was busy 13-16 ms a frame. It was the limit in some periods (busy 87%) and not in
  others.
- The game's main thread spent 32% of its time in page faults, half of that waiting for copies
  back.

## What follows from it

The draw thread mostly pays for emulating shared memory: CPU-written pages tracked by
protection, copies back for the CPU, and waits. It pays much less for translating draws.
Replacing shaders does not touch that cost. It helps only the 13-16 ms on the GPU, and only for
heavy passes.

So the order is:

1. **Own the data the game writes every frame.** Find the guest memory behind the faults and
   rewritten buffers: per-frame constants, dynamic vertex data, particle buffers. Read it where
   it is known to be fresh, without tracking its pages. This is the biggest cost on the draw
   thread.
2. **Remove the readbacks the CPU waits on.** The readback report names the compute shaders
   writing the most-waited blocks. Where a native pass produces that data, it can also produce
   the CPU's copy ahead, or the CPU's read can be served without a wait.
3. **Native shaders for the heavy GPU passes.** Rank them with per-hash GPU timing
   (`INFAMOUS_GPU_PROFILE`), not by their order in the frame.
4. **Own high-draw stretches** (the scene P451 with 2845 draws, the transparents P459-P460, the
   shadow atlas), once 1 and 2 have made the per-draw cost the largest one left.

## Measuring

- The periodic `Perf:` lines in the log: fps, how busy the GPU thread is and on what, and whether
  the host GPU is the limit.
- `INFAMOUS_GPU_PROFILE`: GPU time per shader hash.
- `INFAMOUS_REPEAT_TIMING`: the cost of the full draw path against repeat draws.
- The `Readbacks:` lines: which memory the game waits for.

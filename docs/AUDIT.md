# inFAMOUS Second Son PC — Phase 0 Architecture Audit (2026-11-01)

Source: `Downloads/InfamousSecondSon-PC`, HEAD `ba365e31` (21 commits) + **uncommitted WIP in 10 files**
(`perf_profiler.*`, `liverpool.*`, `buffer_cache/*`, `vk_rasterizer.*`, +84 lines). No source changed by this audit.

## 0. Feasibility verdict

| Question | Answer |
|---|---|
| "Convert the shadPS4 core into a true native renderer" | **Not literally.** The game's own PS4 code (eboot, runs natively on x86-64) builds the frame as PM4 packets + GCN shaders. A renderer that doesn't consume that stream means reimplementing Sucker Punch's engine (scene graph, materials, streaming) — years, and `native-pc/` research shows the formats aren't even documented yet. |
| What *is* achievable | **Per-pass HLE renderer**: keep PM4 as the source of truth, identify every pass by shader hash, and replace or extend passes with host-authored Vulkan (already proven: `vk_shader_hle.cpp`, `host_shaders/game/particle_light_walk.vert`, `host_passes/pp_pass.cpp`, DLSS on the game's own TAA inputs). Over time most of the frame's expensive passes become ours, which is what "native" means in practice. |
| Phases 1, 2, 4, 6–11 | Feasible, incremental. |
| Phase 3 in-game menu | Feasible as now: overlay drawn **inside** the game's pause menu (`pc_settings_layer.cpp`, prompt in the game's bottom bar) — not a separate window. Adding real rows to the game's own UI data needs UI-format RE (high cost, low gain). Map/skill-tree mouse: feasible via the existing pixel-probe approach (`menu_probe.cpp`) + eboot state RE. |
| Phase 5 ray tracing | RT shadows + AO via `VK_KHR_ray_query` on **static world geometry** are feasible after a pass map + VS-output capture. Reflections feasible but costly on 8 GB. Skinned chars, GI, path tracing = research. RR only once all inputs are verified. GTX 1650 has no RT hardware → off. |

## 1. Current architecture

```
eboot.bin (PS4 x86-64, runs natively)            app/main.cpp, launcher.cpp, app_settings.cpp (settings.ini)
  │ HLE libs: src/core/libraries/* (kernel, pad, save_data, videoout, gnmdriver, audio …)
  │ cpu_patches.cpp (SSE4a/trampolines), memory_patcher.cpp (render-size patches), mouse_aim.cpp, cutscene_skip.cpp
  ▼
gnmdriver.cpp  sceGnmSubmitCommandBuffers / sceGnmSubmitAndFlipCommandBuffers (:2250-2362)
  ▼
render/amdgpu/liverpool.cpp  Liverpool::ProcessCommands → PM4 decode (DCB/CCB/ACB tasks), fences/waits
  ▼
render/vulkan/vk_rasterizer.cpp (5.5k)  Draw/Dispatch → skip/cull/merge fast paths (fast_paths.h, multi-draw)
  ├ shader_translator/ (GCN→IR→SPIR-V, 38.6k)  → vk_pipeline_cache / vk_pipeline_compiler (async) / cache_storage (+bundled .pack)
  ├ texture_cache/ (detile, tex_replace key icons)   buffer_cache/ + page_manager (guest-memory tracking)
  ├ vk_draw_pipe.h / vk_command_recorder.cpp  DrawRecorder + CommandRecorder threads (draw_thread)
  ├ vk_shader_hle.cpp + host_shaders/game/*    per-shader replacements
  └ vk_dlss.cpp / vk_dlss_upscale.cpp (Streamline: DLSS SR, FG 2-4x, Reflex) ; host_passes/fsr_pass (FSR1), pp_pass
  ▼
vk_presenter.cpp / vk_swapchain.cpp → imgui overlays (pc_settings_layer, game_menu_mouse, kbm_help, notifications)
```
Threads: game threads · GPU command (PM4) · DrawRecorder · CommandRecorder · pipeline compilers · presenter.

## 2. Feature inventory (existing)

| Area | Status | Where |
|---|---|---|
| Boot → gameplay, saves | Working (user-confirmed 10-26) | `save_data/savedata.cpp`, `save_backup.cpp` |
| DLSS SR (DLAA–Perf, model K/M/L/J) | Working | `vk_rasterizer.cpp:363-491` uses the **game's own motion-vector + depth targets** (`Dlss::ResolveTextures`) |
| DLSS FG 2x/3x/4x + Reflex | Working per user 10-25 (base fps drops 55-65→35-45) | `vk_dlss.cpp:646 TagFrameGenInputs`, hudless tag |
| FSR | **FSR1 only** (spatial) | `host_passes/fsr_pass.cpp`, `host_shaders/fsr` |
| Quality presets Auto/Lowest-High/Custom | Real | `app_settings.cpp ApplyQualityPreset` |
| render_resolution | Real (eboot patch) | `memory_patcher.cpp:387` |
| shadow_detail | Real but narrow: culls small casters | `app_settings.cpp:608` → `INFAMOUS_SHADOW_CULL` → rasterizer |
| reflection_detail | Real but narrow: culls <200-tri objects in reflection view | `app_settings.cpp:638`, `vk_rasterizer.cpp:1392-1410` |
| texture_detail | Real but narrow: drops top mip of large textures | `image_view.cpp:70` |
| In-menu PC settings (Display/Graphics/DLSS/Controls tabs, mouse, LIVE/RESTART tags) | Working | `pc_settings_layer.cpp` (1.2k) |
| Menu mouse on Options lists | Working (pixel probe of the game frame) | `menu_probe.cpp`, `game_menu_mouse.cpp`, `game_menu.h` |
| Mouse aim 1:1, KBM, key icons | Working | `mouse_aim.cpp`, `input/*`, `tex_replace.*` |
| Async shaders, bundled shader cache, all compute prebuilt | Working | `vk_pipeline_compiler.cpp`, `vk_generic_compute.cpp`, `cache_storage.cpp` |
| Crash dumps + report | Working | `signals.cpp WriteDump/ReportCrash/ReportExit` |
| Profiling: sampler, GPU work profile, merge census, frame trace | Working | `perf_profiler.cpp`, `vk_merge_census.h`, `frame_trace.h` |
| Scripted input (bench driver) | Present, env-gated | `input/test_script.h` |

## 3. Missing / partial

| Spec item | State |
|---|---|
| Frame **pass map** (which hash = G-buffer/shadow/light/SSR/post/UI) | Missing — prerequisite for real lighting/shadow/reflection settings and RT |
| Shadow resolution / filtering / distance | Missing (only caster culling) |
| AO/SSAO/GTAO, volumetrics, bloom/exposure/tonemap/grading controls | Missing (needs pass map + shader HLE) |
| SSR quality, RT anything | Missing; no RT extensions enabled (`vk_instance.cpp:425-590` has no `acceleration_structure`/`ray_query`; BDA via EXT only) |
| FSR 2/3/FSR FG, XeSS | Missing. FSR3 FG has a Vulkan path (FidelityFX SDK); XeSS SR on Vulkan exists; **XeSS-FG is DX12-only** → not offered |
| DLSS Ray Reconstruction | Missing (needs RT + guide buffers) |
| Texture quality Low–Ultra, streaming/VRAM budget, HD overrides | Partial (mip drop, key-icon replace by hash). Generic hash-based override loader = small extension of `tex_replace` |
| Anisotropic filtering override, FOV, LOD/view distance | Missing (AF easy in sampler cache; FOV/LOD need eboot RE) |
| World map + skill tree mouse | Missing (pause-menu panels detected via `MenuPanelVertexShader`, no interaction) |
| Pause-menu rows inside game UI | Overlay instead (acceptable; true injection = UI RE) |
| Settings backup, save import/export UI, log split per subsystem | Partial (single log, save_backup exists) |
| Installer, version resource, dependency check, license bundle | Partial (`app.rc`, `LICENSES/`, dlss folder copied by hand) |

## 4. Dependency diagram

```
pass map ──► real lighting/shadow/SSR/post settings ──► presets that mean something
   │
   ├──► VS-output capture (world-space verts) ──► BLAS/TLAS ──► RT shadows ─► RT AO ─► RT refl ─► RR
   │                                                                  ▲
   └──► G-buffer/normal/depth identification ─────────────────────────┘ (denoise/RR guides)
game MV+depth (have) ──► DLSS SR/FG (have) ──► FSR3 SR/FG, XeSS SR
CPU cmd-thread cost ──► every fps target, RT budget, FG base rate
git baseline ──► everything
```

## 5. Prioritised roadmap / implementation order

1. **Baseline** – commit or tag current WIP (needs your call), tag `audit-baseline`, keep `Build\hybrid-prof` exe backups. *(S)*
2. **Repeatable bench** – `test_script.h` scenario (fixed spawn, stand-still + scripted pan) + perf_profiler CSV (avg, 1% low, CPU/GPU ms, VRAM). Run by you; I compile only. *(S)*
3. **Pass map** – extend frame trace/merge census to label every VS/PS hash per pass for one frame; doc `docs/PASS_MAP.md`. *(M)*
4. **CPU perf** – continue parallel draw workers (`parallel-draw-workers` plan): thread-local draw state, worker cache fast path; target cmd thread <50%. *(L)*
5. **Real graphics settings** from pass map: shadow-map resolution (render-target upsizing), AF override, bloom/exposure/tonemap via `pp_pass`, SSR resolution. Remove nothing; each new option only if it changes pixels or ms. *(M each)*
6. **Upscalers** – FSR 3.1 SR (Vulkan, replaces FSR1 option on non-NVIDIA), XeSS SR; FSR FG last. Capability-gated. *(M)*
7. **Texture system** – generic hash override folder (outside install), VRAM budget via `VK_EXT_memory_budget` (already enabled), streaming diagnostics. *(M)*
8. **Map / skill tree mouse** – probe-based hover/click like Options page; panning/zoom → stick emulation. *(M)*
9. **RT PoC** – enable ray_query/AS behind capability check; capture static world VS outputs → BLAS; RT sun shadows composited into the identified shadow mask; measure. Then AO, reflections. *(XL)*
10. **Distribution** – layout per spec, user data in `%LOCALAPPDATA%`, version info, dependency check, installer (Inno Setup), licenses (GPL-2.0 source offer, Streamline/DLSS, FidelityFX, XeSS). *(M)*
11. **QA matrix** – checklist per build (boot, save/load, menus, map, powers, cutscenes, weather, FG on/off) for your test runs. *(S, ongoing)*

## 6. Performance baseline (all unverified on HEAD)

| Date | Build | Result |
|---|---|---|
| 2026-10-11 | original fork | ~57 fps avg, 30-150 ms spikes; GPU cmd thread 95-100% |
| 2026-10-26 23:00 | pre-strip, CUSA00223 log | 70-74 fps, ~6.7k draws/frame, DrawRecorder 97%, CommandRecorder 90% |
| commit `ba365e31` | particle walk shader | bench 86 → 97-101 fps (particle draw 3.7 → 0.2 ms) |
| HEAD + WIP | — | **not measured** |
Bottleneck: CPU-side PM4→Vulkan recording (~2 µs/draw × 6-10k draws), not the RTX 5060.

## 7. Performance testing plan
Same machine, 1080p/1440p fixed, same preset, same save + `test_script.h` route, 3 runs × 60 s after 30 s warm-up, shader cache warm. Record avg, 1%/0.1% low, frametime p99, CPU ms per thread (sampler), GPU ms (timestamps), VRAM (memory_budget), new pipelines/compile stalls, load time. A/B vs previous tag and vs axylpup build on the same route. A change "wins" only if avg and 1% low both improve beyond run-to-run noise.

## 8. Risk assessment

| Risk | Impact | Mitigation |
|---|---|---|
| Every preset forces `draw_thread=true` (`app_settings.cpp:394`) though its comment notes a crash with the Video power | Crash in late game | Targeted Video-power test; keep `draw_thread=false` escape hatch |
| Uncommitted WIP in hot path files | Lost/unknown baseline | Commit or tag before Phase 1 |
| RT on 8 GB VRAM / CPU-bound frame | fps loss, VRAM thrash | PoC behind option, static geo only, measure first |
| Pass HLE drift across game versions (CUSA00004 vs 00223) | wrong replacement | key by shader hash, fallback to translated path |
| Device lost from async readback (10-25) | crash | keep off; regression item |
| Streamline/FG swapchain ownership | boot failure | existing `FrameGenFailed` fallback |
| GPL-2.0 + vendor SDK licences | distribution blocked | source offer, license folder, only redistributable DLLs |
| No runs by me | slow feedback | each batch has one measurable claim for your test |

## 9. Complexity per subsystem
S: baseline, bench script, AF override, settings backup, log split, version info · M: pass map, shadow res, post controls, FSR3 SR, XeSS SR, texture overrides/VRAM budget, map/skill mouse, installer · L: parallel draw workers, FSR FG, texture streaming · XL: RT shadows/AO/reflections, RR · Research: GI, path tracing, true native engine replacement.

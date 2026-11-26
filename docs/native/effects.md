# The powers' effects (effects_quality)

Every sprite of every power (smoke, fire, neon, video, and the world's steam and mist) is one
indirect draw: vs `0xbbd2d927`, ps `0x24dad4be`. Leaving it out (`INFAMOUS_SKIP_VS=0xbbd2d927`)
removes all of the Video power's look. Debris and embers are meshes (vs `0x3ab1ca58`, ps
`0x0f123a9f`); heat haze is ps `0x57c0c46b` / `0x49724ebb` into a 480x270 offset map.

`effects_quality = enhanced` (`INFAMOUS_EFFECTS`; `native` draws the game's look with our shader,
for comparing) does:

- `particle_effects.frag` in place of the sprite shader, taken only when the translated SPIR-V is
  byte for byte the one it was written from. Smoke shades itself toward the sun (3 taps along the
  light in the sprite), lights up at its thin edges against the sun, and has noise seeded by the
  material (`particle_light_walk.vert` puts it in attr7.z and the world position in
  attr1.w, attr5.w, attr9.w; the game writes 0 there). Glowing sprites get brighter middles and dimmer outer parts.
- the native tone mapping (added to `host_passes`): strong saturated colour rolls off along a
  shoulder that ends a little past white and its hottest part goes toward white; bloom is 0.95x,
  0.78x around saturated colour (at 1.6x the neon's haze hid the scene, 2026-11-24); heat haze
  bends 1.5x and splits colours slightly.
- filaments in glowing sprites: world-space noise about five cells across, so trails stay unbroken.
- `particle_debris.frag` (ps `0x0f123a9f`): cracks and hotter middles in embers. Before the Epic
  texture rewrite, which would take it (6 outputs).
- `particle_heat.frag` (ps `0x57c0c46b`, `0x49724ebb`): the ripple bent by itself, faded where it
  meets the scene.
- 2026-11-24: hot red raised toward yellow (it was flat salmon), bloom 0.95x / 0.78x, haze colour
  split +-0.04 (+-0.2 fringed leaves).

Sprite draw on an RTX 5060, Video dash scene, 720p internal (INFAMOUS_GPU_PROFILE=1, averages of
10 s): before the shader was trimmed: the game's 0.11-0.29 ms, enhanced 0.29-0.65 ms. In the neon trail scene, trimmed:
the game's 1.15-1.42 ms, enhanced 1.11-1.17 ms; fps 118.0 against 115.8 (3 runs each).

## The sprites' sort (cs `0xa16fa93a`, always on)

The sprites are sorted far to near by a merge sort whose passes up to 64 entries run in one
dispatch with no barriers between them: on the PS4 the 64 threads of a group are one wave. At 32
threads a wave (NVIDIA) a thread could merge entries not yet written, so each frame lost and
doubled other sprites: smoke, glows, sparks, birds and shore water flickered.
`particle_sort.comp` is the same sort with the threads waiting between passes. Taken in the
generic compute shaders (`PrepareGenericCompute`) when the translation matches;
`INFAMOUS_GAME_SHADERS=0` turns it off. Of the game's 7952 compute shaders it is the only one that
stores and loads the same buffer inside a loop without a barrier in 64-thread groups.

Frame-to-frame blinking (there and back, 24 consecutive frames; smoke plume of the beach save):
13 of 22 frames over 0.5 before (mean 1.1 and 0.8), 0 of 22 after (0.00). Neon scene, whole
picture: 0.063 and 0.036 before, 0.005 and 0.008 after (the sparks).

Test scripts (`INFAMOUS_TEST_SCRIPT`) run with a window that is never shown and no sound.

## 2026-11-25: moving, and no flood

- A clock for the effects' shaders: `PassReplace::g_effects_time` (seconds, 0..1024) in the push
  constants' `jitter_x`, which no translated shader reads.
- Flames: noise that rises eats the sprite from its thin edges, the colour goes by heat (`Flame`).
  Fire is told by its hue: red over green over blue.
- The scene is exposed already (tone mapping exposure 1), and the game's glow is 10 to 50 times white:
  sprites summed to one flat colour and the bloom covered the scene. Past 0.7 a sprite's glow grows as
  x^0.8 (fire: 1 + log2 x), and the tone mapping's shoulder is logarithmic.
- Bloom native: `bloom_bright` (inner taps, bright taps weighted down, coloured halos compressed and a
  little nearer white), `bloom_combine` (B-splines). Sun shafts: 48 steps in place of 16.
- Smoke turns over by itself and its swirls have relief toward the sun; embers breathe; heat haze flows.
- Still the game's: the forward transparents (0x6353e48b, 0x96f2b35d, 0x9274062c, 0xdc01c60a: what
  each is wasn't looked into).

Crash seen once in the Video power's first shot: the particles' CPU update (eboot 0x3fed00) got a count
of 873 MB from the GPU and copied to null. `ApplyParticleCountGuard` leaves such an update out.

## 2026-11-25: water and rain

Off with `effects_quality = original`; `native` draws the game's look with our shaders (looked the
same in the pier save).

- Water (ps 0x29c851e0, vs 0x74c1d309): `water.frag`. More waves (the game's tile at other sizes and
  turns, in gusts), reflections marched through the scene copy at full size (28 steps, 5 refining)
  over the planar ones, absorption by colour, foam where it is shallow. The planar reflection is the
  480x270 target ps 0xc8034cb3 draws (it was listed here as quarter-size transparents). The scene
  copy is from before the fog: hits fade out by 140 m and can't be much brighter than the planar.
- Wet surfaces (ps 0x9215a6e8, full-screen into the G-buffer): `wet_surfaces.frag`. Soft edges of the
  wet film; rings, standing water and water running down walls only while it rains. Rain is the
  ripple strengths, buffer 2 dwords 5-6 (0.1, 0.08; 0 on dry days). Dwords 53-54 of buffer 3 are the
  wetness and stay up on dry days (0.7, 0.49).
- Falling rain (`rain`, `rain.frag`): 7 sheets of streaks around the camera over the scene before the
  motion vectors, against the depth and the game's rain map (roofs), lit by the fog's sky cube. The
  game's own drops are sprites (0x24dad4be) and still drawn.
- Pier save, one run each, fps of four 10 s: game 113 112 108 100, new 108 105 111 100.
- Not seen in play: roofs, night, sunny water up close.

Device lost once in the Aftermath save while turning to the sea (write to address 0, 1 of 5 runs;
the build from before this hung at the same turn, 1 of 4). It looks like one seen at the Video
power's first shots before this: cause not known.

## 2026-11-25: waves, smoke as a volume

- The game's waves are two 64x64 textures it animates. `game_textures.cpp` makes ours: 48 moments of
  a looping spectrum of open water, 256x256 with mips, RGBA16F (slopes, height, squared slopes), in
  70 ms on a thread; 31 MB. `ReadyWater` (pass "water") uploads it before the water's draws bind,
  `BindTextures` binds it as image 0 of ps `0x29c851e0`. `water.frag` reads it at 31 m, 8.9 m and
  2.3 m a tile, each looping at its own deep-water pace, up to 4 samples along the footprint. The
  variance the mips average out widens the glint and blurs the reflection. Both translations of the
  shader are taken (the second has a signed large-wave texture, which ours doesn't read). `native`
  draws the game's water.
- Smoke sprites wider than about 10 pixels are marched as balls (`Puff`, 2 or 4 steps, a second
  lookup toward the sun), the noise carried with the sprite. Noise fixed in the world smeared into
  flat bands as the puffs passed it; dithered steps showed a pattern.

Stutters found in a 10 minute session's log:

- Below Epic each texture pack picture was read whole on the draw thread and turned down
  (`TryReplace`): 4,580 reads, frames up to 2.2 s. Left alone before reading now.
- Generic compute shaders not used before were built on the GPU command thread, 1.5 ms each, up to
  75 a second. Built ahead on compiler threads now: all of them from 6 GB of video memory, else as
  their dispatches are seen ahead.

## 2026-11-25: sprites by what they show, sparks, foam

- The sprites are told apart by what they show. `GameTextures::UpdateSprites` copies the game's 512
  array into one of ours (bound in its place, vk_rasterizer.cpp) with two layers more: a table of
  each sprite's class (layer 16) and tiling noise (layer 17). Classes come from
  `sprite_art.inc`, by the hash of a sprite's 16x16 mip read back from the GPU: layers move between
  areas, contents don't. `INFAMOUS_SPRITE_ART=1` logs the hashes; `INFAMOUS_EFFECTS_TINT=1`
  colours sprites by array. Log: `Sprites: N of M known by what they show`.
- `particle_effects.frag` by class: water (froth, mirrored sky, glint, eaten edges), video (square
  texels, torn rows, colours apart, lamps up close), arcs (beats, white cores), sparks (flicker),
  fire (never hue-turned or whitened), glass; litter and signs keep the game's look.
- The layer of noise replaces the hashes: the sprite draw in the neon scene went from 0.14-0.30 ms
  to 0.19 ms (INFAMOUS_GPU_PROFILE=1), in the video scene it is about equal (0.12-0.16 ms).
- Sparks of our own: `sparks.comp/.vert/.frag`, `DrawSparks` in game_passes.cpp, run from
  `ReadySprites` before the game's sprite draw (host pass `sprites`; indirect draws call
  `RunHostPass` for it). 16384 slots on the GPU. It reads the game's sprites as their vertex shader
  binds them (vs buffers 14 view, 3 sprites of 96 bytes, 1 order, 5 materials, and the draw's
  arguments for the count) and writes nothing of the game's. Embers rise from fire, hot sparks fall
  and bounce on the depth buffer, motes swirl off neon arcs, drops
  splash from water (dust wears the same pictures: told apart by its brown). Sparks have no motion
  vectors, like the game's sprites. `INFAMOUS_SPARKS=0` leaves them out: 77.4 fps against 77.2 with
  (fire scene, GPU-bound). The sprite draw's preceding barriers grew by about 20 us with them.
- `water.frag`: the pale wash over what is under shallow water is gone (our own light was too
  strong there), foam runs up the shore in lines of lace and bubbles.

## 2026-11-26: power lights, vent smoke, fewer sparks

- Powers light what is near them: `power_lights.comp` (mode 0 gathers bright sprites into 1024
  hashed cells sized by distance, mode 1 turns the strongest into up to 64 lights) and
  `power_lights.frag` (full screen, added before the sprites, reads the depth and the lighting
  dispatch's albedo and normal images, `NoteGBuffer` on cs `0xce1675e0`). Wrapped diffuse, a
  Fresnel shine and a short screen-space shadow for the strongest light. A sprite only counts when
  its glow is well above its lit colour, so smoke and dust light nothing. Many of neon's and
  video's glows are flat pictures (class 10): they count too, else almost nothing passed and the
  few lights reached about 30 cm. Light falls off as 1/d^2 in cm, so the summed glow is scaled up
  16 times: lights now reach several metres. Neon rooftop: 93.7/93.5/84.6 fps against
  93.1/96.5/89.7 without, within run-to-run spread.
  `INFAMOUS_POWER_LIGHTS` sets the strength (default 1, 0 leaves them out).
- Vent smoke (the smoke Delsin drains) was three puff pictures classed as water, so it drew as clear
  bubbles with hard rims or not at all. They are smoke now (`sprite_art.inc`), and smoke has its
  own look: the picture's shape billowed by noise, fine swirls as thickness, four steps toward the
  sun for self-shadow, light through thin edges. Landing dust and smoke bombs use it too.
- Neon: fewer, smaller and shorter motes per shot. Video: no more pixel sparks; sprites break up
  block by block at their edges with bright rims, lines fixed in the world and an upward sweep.

## 2026-11-26: power lights over water, the weather

- Using a power over water lit what is under it: the water writes the depth (P465, P466), and
  `power_lights.frag` lit that surface with the G-buffer of the dock below, whose screen-space
  shadow then cut comb-like teeth into it. `ReadyWater` now copies the depth as the water's shader
  reads it (before its own, its texture 4) into an R32F target of ours (`opaque_depth.frag`), bound
  to the lights as binding 11; pixels whose depth changed since are left unlit. Without water in a
  frame the depth itself is bound. Powers still light the rooftop.
- Weather (enhanced; `INFAMOUS_WEATHER=0` leaves it out): `PassReplace::g_rain`, the wet surfaces'
  ripple strength eased over about a second. Rain thickens the mist of `volumetric.frag` (x3.2,
  banks evened out). The tone mapping grades by it (`Weather` in tonemap.frag): dry, more colour in
  greyer tones, warmer highlights, cooler shadows, an S-curve; rain, cooler and greyer with deeper
  contrast. Rainy pier, alternating 50 s runs: on 103.2 / 114.9 fps, off 109.3 / 108.1.

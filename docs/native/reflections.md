# Screen-space reflections (P444-P450)

Quarter-size (480x270 at 1080p) reflections of the lit frame, traced after the tiled lighting
(P443) and composited at full size by the first draw of P451 (ps `0xd08aae1`, still the
game's). All made natively (`game_passes.cpp`). Every target is RGBA16F with the BGRA export
swap, which the passes apply from the colour buffer (export map `0x03000102` expected).

| Pass | Game ps | Host pass | Writes | Reads |
|------|---------|-----------|--------|-------|
| P444 | `0xc0edcaf3` | `ssr_half` | 960x540 | depth, its stencil, lit frame (P443) |
| P445 | `0x1bb30935` | `ssr_quarter` | 480x270 | P444 |
| P446 | `0x204f45fe` | `ssr_trace` | 480x270 | P445 (point and bilinear), G-buffer normals, history |
| P447 | `0xbb06bcb3` | `copy_scaled` | history | P446 |
| P448 | `0xdac9874d` | `ssr_fill` | 480x270 | P445, P446 |
| P449, P450 | `0xd5da1f3b` | `ssr_blur` | 480x270 | P448, then P449 |

Linear depth throughout is `1 / (scale * d + bias)` with the shaders' own constants (0.1, 1e-7).

## Downsamples (P444, P445)

- P444: each pixel is the 2x2 of the frame below it (texel loads). Depth under 1e-5 (sky) is
  left out; the other three are weighted by `1 - saturate(0.01 * |lin - lin00|)`. Alpha: the
  top-left depth, negative unless stencil bit 5 is set: negative alpha marks the pixels to trace.
- P445: a bilinear 2x2 of P444 (constant 4 is the size ratio, 2), side weights lowered the same
  way by |alpha|. Alpha: the nearest texel's, sign kept.

## Trace (P446)

For pixels with negative alpha: the view-space position from the screen position and depth
(buffer 1, dwords 16-31), the G-buffer normal (octahedral in zw; the translated shader fetches
mip 1 of a one-mip view, kept as is), the view ray reflected about it. Rays facing the camera
by more than `dot >= 0.25` are skipped. One unit along the reflection is projected (buffer 2,
dwords 0-15) to get a screen direction and a depth slope; the ray is marched 2.5/540 of the
screen per step, up to 100 steps, until it is behind the quarter frame's depth by less than
three steps' depth. A hit takes the bilinear quarter frame halfway into the step, its weight

```
fade  = c12 * saturate(2 - 0.02 * steps) * (1 - saturate(0.0005 / lin(hit) - 1.5))
w     = fade * (4/3 * facing - 1/3) * saturate(10 * y) * (1 - 10 * saturate(|2x - 1| - 0.9))
out   = (2 * (colour * w, w) + history(reprojected, moved at most 0.01)) / 3
```

with the reprojection from constants 0-11. Misses give history / 3.

## Fill and blur (P448-P450)

- P448: the average of P446 two texels each way along the row and column, each weighted by its
  alpha times `saturate(0.005 * (lin - lin0) - 1)` (only surfaces farther than this pixel's),
  blended toward the pixel's own by `saturate(10 * alpha)`.
- P449, P450: a 9-tap Gaussian (0.07105, 0.0569, 0.02921, 0.00962, 0.00203; times 3.75136) of
  one texel steps, horizontal (constants 18-19: 1/480, 0) then vertical (0, 1/270).

## Checks

Each shader was compared with the decompiled game shader in double precision on random inputs
(P446 with its loop and branches: 400 scenes, 173 hits up to 65 steps): identical, apart from
float vs double literals in the models. A one-constant mutation in the P446 model is caught.

## 2026-11-26: full-size reflections on glossy surfaces (enhanced)

The composite (ps `0xd08aae1`, P451's first draw) adds `ssr.rgb * (frame.w / ssr.w)` from its
image 2 (the quarter-size result, bilinear, at a uv bent by the two normals' difference) to its
image 3 (the lit frame, 0x2fdde0000 from P443), where stencil bit 5 allows. Its weight on wet
asphalt is small, and the quarter-size result leaves rows with weight 0.

`ReadySsrMirror` (host pass `ssr_mirror`, on with enhanced; `INFAMOUS_SSR_MIRROR=0` off, `=2`
shows red: glossy, green: the game reflects, blue: our ray hit) runs before the composite binds
and draws `ssr_mirror.frag` at the lit frame's size from the composite's own views of images 2
and 3 (so the channels are as it reads them), the lighting dispatch's depth (image 0) and
gloss (G-buffer 2, image 4, w), and `ssr_trace`'s screen/view matrices. Its image is bound in
place of image 2 for that draw (vk_rasterizer.cpp, BindTextures). Elsewhere it is the quarter-size
result. Where gloss passes 0.55-0.85: a ray traced at full size (72 steps from 2 pixels, growing
4.5% a step, 6 halvings), the lit frame point-sampled at the hit, faded at the screen's edge and
the march's end. It replaces the game's colour and is up to 3x as strong, with weight 1, so the
composite's own reflection weight still scales it.

Rainy pier: the railing and Delsin mirrored in the wet deck. ~101 fps against 104-108 without
(one 50 s run each); the dry forest unchanged.

2026-11-26, later: the game's quarter-size result leaves every other row at weight 0. Read 1:1 at
full size those rows showed as horizontal stripes on wet roofs, so `ssr_mirror.frag` now takes a
weighted sum over the neighbouring texels (rgb is premultiplied by w) and writes it normalised.

Correction (same day): the stripes were not the reflections. They came from the enhanced ambient
occlusion's 2x2 per-pixel pattern, which ao_blur (taps two texels apart) never averages; see
ambient_occlusion.md. `ssr_mirror.frag` now passes the game's result through premultiplied
(a fifth of the weighted sum) and caps colours at 64: a lamp or headlight made 3x as strong
passed half float's range, and DLSS turned the infinities into black blocks on wet streets.

## 2026-11-26: the composite replaced

The game's composite (ps 0xd08aae1) reads the reflection at `uv + 0.1 * (smooth normal - detail
normal)`: in rain the ripples move that by up to about 60 pixels. That was fine for the blurry
quarter-size result, but it tore the sharp full-size one into jagged, wavy strips that changed with
the view angle. The host pass `ssr_mirror` (`RunSsrComposite`) is now the composite itself. It
blends over the target as the game's draw does (SrcAlpha / 1 - SrcAlpha, colour and alpha) and
reads the game's four images plus the G-buffer depth and gloss. Away from glossy surfaces it is the
game's result with the game's ripple offset. On glossy ones the traced colour is moved a fifth as
far, so the rain wrinkles the reflection without tearing it. This is one pass where there were two.

Tracing changes:
- The hit test is in centimetres along the view (35 cm + 2.5% of the distance, or 3/4 of the
  step), not 3 depth-steps. Rays now pass behind poles, leaves and people instead of smearing
  them down the street.
- Refining the hit uses the same test.
- A hit on a surface facing away from the ray is dropped.
- The march is 56 steps from 1.5 px growing 6% a step, with a per-pixel start offset, so edges
  show as fine grain that the upscaler smooths, not as stair steps.
- The boost is up to 3x at a grazing look along a street, and about 1.6x looking down.

## 2026-11-26: red and blue were swapped

The replaced composite passed (b, g, r) to Export(), which already places the channels as the target holds them, so every reflection it drew had red and blue swapped: orange lamps and the low sun reflected as blue streaks on wet streets at night. It now passes plain (r, g, b). The grazing boost is lowered from up to 3 times to up to 1.6 times the game's.

## 2026-11-29: strips fixed, cheaper, and quality levels for 4 GB cards

Strips everywhere (reported with ssr_quality = epic; not reproduced on the rainy bridge, so the two causes below are suspected, not confirmed):
- ssr_trace's hit test was three of its own steps deep. High and epic stepped 1.7 and 2.5 times finer
  than the game, so the test was that much thinner and rays passed behind edges in whole rows; the
  composite showed those empty rows as strips. The test is now three of the game's steps (2.5/540)
  deep at every level. High is 165 steps of 2/540, epic 300 of 1.5/540 (was 220 and 450): the same
  reach, a third fewer taps.
- The composite read the game's result with one bilinear tap; its rows of weight 0 showed. It now
  reads a tent of four taps half a quarter texel apart, and the rain moves the read a third as far
  as the game's offset (the traced colour a tenth), which no longer tears it into strips.

The full-size march:
- Only where the frame reflects at all (lit frame w over 0), the surface is glossy, and flat within
  its 2x2 quad (fwidth of the smooth normal under 0.04-0.16). Rocks, people and debris no longer get
  one noisy mirror ray each, and nothing is drawn over pixels the game gives no reflection.
- The hit test compares linear depth (1 / (scale * d + bias), ssr_trace's constants 13 and 14)
  instead of two screen-to-view transforms and distances a step.
- Steps by ssr_quality: off and low none (the game's result only), medium 24, high 32, epic 40,
  each growing so they reach about as far as the 56 before; 5 halvings (was 6).
- INFAMOUS_SSR_MIRROR=2 shows 0.4 per channel (it is drawn before tone mapping and bloom; 20 was
  white everywhere).

Measured on the rainy bridge (RTX 5060, DLSS quality, epic): old and new both 60-67 fps, GPU 13.6-16 ms a frame, the GPU command thread 71-87% busy; no measurable difference. VRAM peak 3.3 GB at epic textures.

Low end: the lowest and low presets set ssr_quality = low (the coarse trace, 0.30 of the screen against PS4's 0.46). On cards with under 5 GB of video
memory the launcher's defaults are effects_quality = original and ssr_quality = low (a GTX 1650
starts at the low preset). Only a missing key takes the default: installs whose settings.ini already has effects_quality = enhanced keep it.

## 2026-11-29, later: bars and boxes on wet streets (user's night rain screenshots)

A frame trace showed the cause in the quarter-size chain: the result has filled and empty rows by
turns, one quarter texel tall, which the game's horizontal blur smears into bars and its vertical
one does not fill (seen in the dumped 480x270 targets, P448-P450). Read at full size those were
the "boxes of rectangles". The composite now reads the game's result five quarter rows tall in a
1-2-3-2-1 tent, two columns half a texel apart, normalised by the taps that hold a reflection, and
fades it out only where under a third of the kernel is filled. Why the rows alternate is not found.

ssr_trace's normal is read from mip 0 when the view has no mip 1 (the game asks for mip 1 at mip
0's coordinates; the PS4 clamps to the last mip). The streaks stayed after this alone.

The full-size march's curvature gate is now fwidth(smooth normal) 0.02-0.08 (was 0.04-0.16):
clothes and bodies get no mirror rays.

## 2026-11-29, evening: bars still there in night rain (user's screenshots)

Reflections of bollards, people and the car showed as horizontal bars with gaps on wet streets.
The full-size march (epic: 40 steps from 1.5 px, growing 8.5% a step to about 40 px) moved only its
start per pixel, by up to 1.5 px, so the far steps were in lockstep between neighbouring pixels and
a thin thing was caught or missed in whole rows. Each sample is now moved by a fraction j of its own
step (sample k at s0 (g^(k+j) - 1) / (g - 1)), with j from interleaved gradient noise that changes
every frame (frame index 0-63 in push constant 45): the misses are grain the upscaler averages.

ssr_trace (the quarter-size trace, every level) started every pixel exactly one step out, the same
lockstep at quarter size; it now starts 0.5-1.5 steps out by the same noise (frame index in its
push constant 58), which the history (a third a frame) averages. Not checked in night rain: the
test save loads at sunset; the wet pavement there shows no bars and nothing new.
## 2026-11-29: cheaper shaders, and our passes in the GPU profile

INFAMOUS_GPU_PROFILE now times our own draw passes, listed as the game's pixel shader hash plus
0x100000000 (vk_rasterizer.cpp). RTX 5060, sunset street, epic, before / after:

| Pass | Before | After |
|------|--------|-------|
| scene_fog (with volumetric.frag) | 251 us | 192 us |
| ssr_mirror (the composite) | 151 us | 142 us |
| ssr_trace | 128 us | 130 us |
| ambient_occlusion | 103 us | 103 us |

- ssr_trace stops a ray once it leaves the screen's sides or top. What it found there got weight
  0 anyway, so the result is the same, but up to 300 steps (epic) are saved on rays going up a
  street. The sunset test view has few of those, so the gain is not measured there.
- ssr_mirror reads the game's result (ten taps) only where the traced colour does not replace it
  outright.
- volumetric.frag: the noise multiplies once per cell, not per corner, giving the same values, and
  the fog banks are found every other step and kept for the next.

These passes are about 0.6 ms of a 10 ms GPU frame. The frame is held back elsewhere: the draw
recording thread is 95% busy (7.5 ms a frame recording 5,560 repeated draws), and the GPU waits
on it. The ~1.9 ms the profile puts before the game's copy shader 0xbb06bcb3 is that wait. It
stayed the same with the copy made natively, at 8 us.
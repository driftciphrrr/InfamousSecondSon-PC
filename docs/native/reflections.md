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

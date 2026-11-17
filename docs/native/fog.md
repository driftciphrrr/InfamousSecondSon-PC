# Fog over the quarter-size transparents (P462)

After the quarter-size transparents (P459, P460: 480x270 at 1080p), P462 fogs them in place. It
reads its own target, so the pass first copies the target to a host image and samples that.
P463 and P464 then blur the result (`bloom_blur`).

| Pass | Game ps | Host pass | Writes | Reads |
|------|---------|-----------|--------|-------|
| P462 | `0x2b2522ff` | `quarter_fog` | 480x270 RGBA16F (in place) | quarter depth (P460), 32x32 sky cube (6-layer array), the target |

## Inputs

- Pixel shader buffer 0, dwords 0-12 and 17-19: the fog's near and far amounts (0, 1), start
  distance (2), the colour's falloff (3), near and far scales (4, 5) and start (6), the height
  fog's terms (7-12), and the sky's amount, height scale and bias (17-19).
- Buffer 1, dwords 0, 1, 4-7: the depth's bias and scale, then the plane and offset that give the
  distance along the ray.
- The view ray comes from the vertex shader's buffer (dwords 32-42), as an affine function of the
  clip position. The full-screen triangle gives the clip position as (2u - 1, 1 - 2v).

## The model

```
ray  = M * (x, y, 1), with z negated;   e = ray / |ray|
cube = sky[face(e.x, e.y, -e.z)]         (the face and texel picked by hand, as the game does)
dist = |e * |ray| / (scale1 * depth + bias1) - plane distance|      (buffer 1)
col  = cube * ((s4 - s5) * exp(-s3 * max(0, dist - s6)) + s5)
f    = surface: (a0 - a1) * exp(-fog(dist)) + a1,  with the height fog unless |e.z| <= 1e-4
       sky:     a17 * smoothstep(saturate(a18 * -e.z + a19))
out  = f * (col - before) + before       (written as the game's B, G, R, B before the export map)
```

Nothing is written where col and f are all 0, or for the sky when its smoothstep input is 0.
Writing the old colour back would not be the same: alpha gets the blended blue.

The texcoord has its lowest bit cleared, as the game's shader does on sample 0. Depth and the
target are read through sampler 0, and the cube through sampler 1, each as point or bilinear
like the game's. Anything not clamped to the edge is left to the game.

## Checks

The decompiled game shader and the host shader were compiled together as C++ in single
precision, with no contraction, and run on 200000 random pixels, constant sets, depth fields
with sky, and cube and target functions. Every branch was covered: the sky discarded, the sky
fogged, a surface with and without height fog, and a surface discarded. The two were bit-identical
after the fp16 clamp. Changing a constant on the game's side is caught.
Both were given the same texcoord and ray. On the GPU the host pass works them out from the
pixel position instead of interpolating them, so there it matches to within a few ulps.

The pass is used only with the game's vertex shader `0xa743d220`, since the ray's layout is
that shader's. In the frame traced, all three of the game's P462 draws use it.

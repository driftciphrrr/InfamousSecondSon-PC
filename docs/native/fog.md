# Fog (P462, P468)

## Over the quarter-size transparents (P462)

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

## Over the full-size scene (P468)

After the scene's transparents (P465-P466), P468 fogs the full-size scene in place with the same
model as P462, with two differences: the distance is straight along the ray, and light scattered
toward the sun is added to the sky cube's colour, let through by the sun shafts' occlusion
(P454-P457) near the camera. Like P462, it copies its target first and samples the copy.

| Pass | Game ps | Host pass | Writes | Reads |
|------|---------|-----------|--------|-------|
| P468 | `0xf3ce73fa` | `scene_fog` | 1920x1080 RGBA16F (in place) | full-size depth (P466), the shafts (240x135 R8, P457), 32x32 sky cube (6-layer array), the target |

Inputs: pixel shader buffer 0, dwords 0-24 (P462's 0-12 and 17-19, plus the sun's colour 13-15,
the phase function's g 16, the direction toward the sun 20-22, and the shafts' start and slope 23,
24); buffer 1, dwords 0 and 1 (the depth's bias and scale). The ray comes from the vertex shader
`0x36d2821f`, laid out as `0xa743d220`'s but with z not negated.

```
e     = ray / |ray|,  dist = |ray| / (scale1 * depth + bias1)
phase = (1 + g^2 + 2g dot(sun, e))^-1.5
light = sun colour * phase,  surface only: * (s + f - f s),
          s = shafts(uv), f = saturate(a24 * (dist - a23))
col   = (sky[face(e)] + light) * ((a4 - a5) * exp(-a3 * max(0, dist - a6)) + a5)
f, out, discard: as P462 (with e.z where P462 has -e.z)
```

The shafts are sampled at the unrounded texcoord, through sampler 1 with the cube; depth and the
target through sampler 0.

Checked as P462: the decompiled game shader and the host shader in C++, single precision, no
contraction, 200000 random pixels over 4000 constant sets, with sky, sky discarded, surfaces with
and without height fog, no in-scatter and no surface fog: bit-identical. Two deliberate slips (the
shafts at the rounded texcoord; the distance off by 1e-4) were caught. Used only with the vertex
shader `0x36d2821f`.

## Volumetric (2026-11-25, effects_quality = enhanced)

`NoteSunShadow` keeps, from the last cascade's mask (ps `0x624af48a`: buffer 1 dwords 32-47, texture
3), the far sun shadow map (about 400 m across, 8192 px on Epic) and its matrix from the camera. That
cascade is still in the map at P468 (the sprites read it after). `volumetric.frag` marches 18 steps
of each ray to 190 m at half size through it: the share of the way in the sun, and the light of a
thin low mist of our own in drifting banks. `scene_fog.frag` filters it 4x4 by distance, lets the
fog's sunlight through by it (weighed by the part of the fog within the map's reach, the rest is in
the sun) in place of the screen-space shafts, and lays the mist over.

- Without a shadow map noted in the frame (night, interiors) scene_fog draws the game's fog.
- The transparents' quarter-size fog (P462) is still the game's, as are the sprites' own fog terms.
- The host pass wrote its result as B, G, R before the export map, which already swaps: red and
  blue came out swapped ("washed blue at night", 11-17). Fixed in `scene_fog.frag` and `rain.frag`.
  `quarter_fog.frag` has the same line and stays off.

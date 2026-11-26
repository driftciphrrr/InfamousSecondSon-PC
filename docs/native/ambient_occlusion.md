# Ambient occlusion (P422-P425)

Half-size (960x540 at 1080p) screen-space occlusion, read with the linear depth by the
decal/G-buffer draws of P426 (ps 0x85940765, 0x3539184e). Four full-screen draws, all made natively (`game_passes.cpp`):

| Pass | Game ps | Host pass | Writes | Reads |
|------|---------|-----------|--------|-------|
| P422 | `0xc5589edb` (vs `0xe7376f3c`) | `linear_depth` | R32 linear depth | full-size D32 depth |
| P423 | `0xa43fe5bd` (vs `0x3f94c5dc`) | `ambient_occlusion` | R8 occlusion | normals (RGBA16 G-buffer), linear depth |
| P424 | `0x4b2aa69c` | `ao_blur` | R8 (horizontal) | linear depth, occlusion |
| P425 | `0x4b2aa69c` | `ao_blur` | R8 (vertical) | linear depth, P424's result |

Both custom vertex shaders draw the usual full-screen triangle; their texcoords are shifted by
the pixel shader's own constant buffer (bound to the vertex shader too), dwords 2-3: a quarter texel
(0.25 / 960, 0.25 / 540). P422 shifts its only texcoord; P423 only the normals' (attr0.zw),
not the depth's (attr0.xy). All samplers are point, clamped; every texcoord's x has its low
mantissa bit cleared, as the GCN shaders do.

## Linear depth (P422)

`1 / (c1 * depth + c0)`, clamped to +-65504 unless NaN or Inf. In the traces c0 = 1e-7,
c1 = 0.1.

## Occlusion (P423)

Constants (floats of the pixel shader's buffer 0):

- 4, 5: kernel scale x, y (in texcoord units at depth 1; x/y is the aspect); 6: tap height
  scale; 7, 12: output scale `c12 / (c7 * dd)`; 8, 9: depth clamp; 10, 11: distance fade
  `clamp(c10 / dd * diff + c11 * dd)`; 13: output bias.
- 24-151: 64 kernel offsets (x, y); 152-215: 64 tap heights. Fixed: the same in every trace
  (11-13 to 11-16), so given as specialization constants, checked bit-exact each draw.
- 216-218, 220-222, 224-226: the 3x3 taking the decoded normal to (screen x, screen y, depth).

Per pixel, with `d0` the linear depth and `n` the octahedral normal from the G-buffer's rg:

```
inv   = 1 / max(c8, min(c9, d0));   dd = d0 * inv
r     = M * n                         // screen offset and depth slope along the normal
base  = uv + r.xy * inv
plane = dd * r.z + d0;  hs = c6 * dd
for each tap i:
    h    = height[i] * hs
    diff = (lin_depth(base + offset[i] * (c4, c5) * inv) - (plane - h)) * 0.5
    sum += max(0, min(h, diff)) + clamp(c10 / dd * diff + c11 * dd, 0, 1) * h
out = c12 / (c7 * dd) * sum + c13
```

Checked against the decompiled game shader in double precision on random inputs: same result
to 6e-16 (the sum's order differs from the game's interleaved one; under the R8 target's step).

## Blur (P424, P425)

Five taps along `o1` (constants 16-17, weight 0.6) and `o2` (18-19, weight 0.1) both ways, the
centre at 1; each side weight times `1 - saturate(c20 * |d - d0| / d0)` on the linear depth.
One texel horizontally (P424: 1/960, 2/960), then vertically (P425: 1/540, 2/540); c20 = 100.

## 2026-11-26: horizon occlusion on top (enhanced)

The AO target is visibility: `out = c12 / (c7 dd) sum + c13`, in traces 0.909 / (1812 dd) and
0.0909, so 0.09 (closed) to 1 (open). With `effects_quality = enhanced` (`INFAMOUS_GTAO=0` leaves
it out) `ambient_occlusion.frag` multiplies the game's value by the square of a horizon-based
(GTAO-style, cosine weighted) visibility: 3 slices of 5 steps each way over 2.2 m (at most 15% of
the screen), turned over a 2x2 pattern that the game's two blur passes average out, with a
multi-bounce lift for an albedo of 0.3, faded out from 50 to 90 m. Positions are the camera's
rays times the linear depth: the rays come from the last frame's fog constants (`view_rays`,
`RunSceneFog`; the fog's depth terms are the linear depth's, 1e-7 and 0.1), normals from the
G-buffer (world space). Gaps between rocks and props, bases of walls and the shade under cars
deepen.

RTX 5060, 50 s each: rainy pier on 112.5 / off 111.1 fps, forest on 67.6 / off 69.0. Within
run-to-run spread.

## 2026-11-26: no stripes, gentler (enhanced)

The horizon pass turned its directions and steps by a 2x2 pixel pattern. ao_blur's taps are two
texels apart, so the pattern survived as fine horizontal stripes over wet roads (strength 3.0
grey levels at period 6 px with DLSS quality, 0.08 after). Now 4 fixed slices at every pixel.
Radius 2.2 m to 1.5 m, and `h^1.5` over the game's occlusion instead of `h^2`, so faces in
mostly ambient light (night, overcast) don't go black.

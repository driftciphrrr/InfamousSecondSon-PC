# Deferred lighting (game cs 0xce1675e0): what it does

The frame's lighting is one compute dispatch (P443 in `frame_passes.md`): 120x68 groups of
16x16 threads, one thread per pixel at 1920x1080. It culls the frame's lights per 16x16 tile and
then lights each pixel from the G-buffer, accumulating into the HDR frame. This file records
what has been worked out from the emulator's translation of the shader, as the basis for the
native version. Nothing here is the game's code.

Status: **structure decoded**; exact shading math to be transcribed while porting.

## Inputs (as bound for the game's shader)

| Binding | What | Notes |
|---|---|---|
| buffer 0 | frame constants (5568 bytes) | dwords below |
| buffer 1 | lights, 20 dwords (80 bytes) each, up to 2000 | sphere + 4 planes |
| buffer 2 | volumes, 24 dwords (96 bytes) each | culled one per thread |
| buffer 3 | per-tile light lists, u16 (written) | 6.5 MB |
| buffer 4..6 | light / projector parameters (176-byte records) | |
| image 0, 5 | depth (D32S8, depth view) | read per pixel; image 5 the same depth |
| image 1 | G-buffer 0, RGBA8 | |
| image 2 | G-buffer 1, RGBA16 unorm | |
| image 3 | sun shadow mask, R8 (the cascades' screen-space result) | |
| image 4 | G-buffer 2, RGBA8 | |
| image 6 | R8 array, 4 layers | |
| image 7 | 8x8 RGBA16F array, 6 layers | |
| image 8 | RGBA16F 1080p | |
| image 9 | 32x32 RG16 unorm | likely a BRDF table |
| image 11 | BC6H 256x256 array, 2048 layers | reflection probes |
| image 12 | BC6H 256x256 array, 8 layers | |
| image 13 | BC1 sRGB 512x1 array, 32 layers | light colour ramps? |
| image 14, 15 | BC6H / BC1 256x256 arrays, 32 layers | projector textures? |
| image 10 | RGBA16F 1080p (written) | |
| image 16 / 17 | the HDR frame, read and written | lighting is added to it |

Samplers: bilinear clamp (no mips), bilinear clamp (mips), bilinear wrap.

## 1. Tile depth range

Each thread fetches its pixel's depth (image 0, at the pixel plus a frame offset from constants
dwords 4..5). Non-zero depths go into an atomic min/max for the tile (shared memory); a depth of
0 (sky, reversed Z) sets a "tile has sky" flag instead.

The tile's range in view space comes from the constants: `z = c25 * depth + c24`, with
`1 / z_max` and `-1 / z_min` kept for the tests, and the range's centre and half width.
The tile centre in pixels is `(offset + tile * 16 + 8)`.

## 2. Light culling (buffer 1, loop over all lights, 256 per pass)

Each thread takes light `pass * 256 + thread` (clamped to the count at constants dword 6; the
pass count is dword 7). A light record (20 dwords):

- dwords 0..3: sphere: centre xyz (view space), radius w. The sign of w is the light's kind:
  negative goes to a list of its own.
- dwords 4..7, 8..11, 12..15, 16..19: four planes (normal xyz, distance w) bounding the light's
  shape more tightly than the sphere.

Coarse test: the sphere against the tile's four side planes (per tile column at constants byte
288 + 16 * x, per row at byte 3504 + 16 * y, 8 dwords each) and against the tile's depth range,
or against the near plane only when the tile has sky.

Fine test (for those that pass): each of the light's four planes against the tile's box in
(pixel x, pixel y, depth): `dot(plane.xyz, centre) - (|a| + |b|) * 8 - half_depth * |c| <
plane.w` for all four.

Results, in shared memory:

| List | Holds | Cap |
|---|---|---|
| bytes 492 / 496.. | lights with negative w that pass both tests | none |
| bytes 0 / 4.. | other lights that pass both | 122 |
| bytes 512 / 516.. | lights passing only the coarse test | 126 |

## 3. Volumes (buffer 2)

If `thread < constants dword 55`, the thread tests volume `thread` (24 dwords: six planes)
against the tile the same way; those inside go to a list at shared bytes 1020 / 1024.. (cap 127).

## 4. Tile light lists (buffer 3, written)

Per tile, 128 u16 entries from `(tile.x + c3 * tile.y) * 128` (c3 = constants dword 3), only
where the index is below the buffer's size (user data dword 182):

1. the lights that passed both tests (up to 122),
2. then the negative-w lights,
3. then a terminator (0xFFFF),
4. then the coarse-only lights, as many as fit in 126 in all,
5. then another terminator.

**Later passes read these lists** (likely the forward pass P451), so a native version must
write them exactly as the game does, even before its own shading is complete.

## 5. Shading: the G-buffer

Only for tiles that have geometry (the tile's max depth is not 0). Per pixel:

| Source | Channels | Meaning |
|---|---|---|
| image 1 (RGBA8) | rgb | albedo, stored sRGB (decoded with the exact sRGB curve: `x <= 0.04045 ? x / 12.92 : ((x + 0.055) / 1.055)^2.4`) |
| image 2 (RGBA16 unorm) | xy | normal, octahedral: `n = 2 * xy - 1`, z = `1 - abs(x) - abs(y)`, folded when z < 0 |
| image 4 (RGBA8) | x | kept for later (shared memory) |
| | z | sRGB-decoded, then `saturate(c32 * v + c33)` |
| | w | gloss; a rational curve gives the specular power-like term (`0.3625 * f(w) + 0.15625`) |
| image 5 (stencil, uint) | bit 0, bit 2 | material flags (bit 2: 0.5 on the shadowed term) |
| image 3 (R8) | x | sun shadow (0 = in shadow) |

Position: the pixel and its depth to view space with constants dwords 8..23 (a 4x4 inverse
projection, by rows: x at 8..10, y at 12..14, depth terms 16..19 and 20..23), minus the camera
at 28..30; the view vector is its normalised negation.

## 6. Shading: the sun

When the shadow mask is above 0: sun direction at constants dwords 36..38. Terms seen so far:
`N.L` saturated, and `(1 + L.V)^5` (a forward-scattering lobe). (Continuing.)

The sun's result is scaled by its colour at constants dwords 40..42 and seeds the pixel's
light sum.

## 7. Point, spot and box lights (buffer 4, 176-byte records)

The pixel loops over its tile's first list (section 4), each light read once per wave
(`subgroupBroadcastFirst`). A record, by dword:

| Dwords | Meaning |
|---|---|
| 0..2 | position (view space) |
| 3, 7 | distance attenuation: `saturate(dist * dw3 + dw7)` |
| 4..6 | colour |
| 8, 9 | intensity terms (scale the diffuse / specular) |
| 10 | size: when > 0, softens the specular for a light of that size: `(1 - g) * saturate(size / max(1, dist - size / 2))` |
| 11 | type: 2 = spot, 3 = box (projector); others point |
| 12..15 | spot: direction xyz and cone scale |
| 16, 17 | spot: cone offset, minimum distance (the light is off nearer than it) |
| 18 | material mask: 1 = skip pixels with stencil bit 0 set, 2 = skip those without |
| 20..35 | box: a 4x4 transform of the pixel into the box (rows of 4) |
| 36..43 | box: a second set of rows for the falloff at its faces |

- Spot: `attenuation * (dist >= dw17) * saturate(dot(dir, L) * dw15 + dw16)`.
- Box: the pixel moved into the box's space; each axis saturated; the light direction is the
  box's when the pixel is closer than 0.01 to its centre, else toward it; attenuation
  `saturate(dw3 * dist + 1)`.
- The BRDF is the sun's (section 6) with the light's direction, and the light's colour and
  intensity scale the result; it is added to the pixel's sum.

## 8. Shadowed spot lights (the second list)

The negative-w lights (shared bytes 496..) are spots with a shadow of their own. Same record,
plus:

- dw 19: a layer of image 6 (R8 array, 4 layers): the light's screen-space shadow, fetched at
  the pixel and multiplied in;
- constants dword `56 + 4 * layer`: that shadow's strength on the bit-2 materials.

The coarse-only list is not shaded here (it goes to the tile lists for later passes).

## 9. Ambient, and the diffuse buffer (image 10)

- Irradiance: the normal picks a face and texel of an 8x8 cube (image 7, an array of 6-face
  cubes; face from the largest axis, the texel `n.uv / (2 |n.major|) + 1.5`), scaled by c39.
- Image 8 (RGBA16F 1080p): per-pixel ambient, floored at c43; its alpha, times c54, an
  occlusion term.
- Image 9 (32x32 RG16): a BRDF table at (`gloss`, `N.V`), its x times the specular colour and
  y times the GB2 term, for the environment's specular.
- c31, c34, c35: per-material ambient scales, chosen by stencil bit 0.

The diffuse lighting (sun + lights + ambient) is **written to image 10** (RGBA16F) as B, G, R, A;
tiles with only sky write 0 there.

## 10. Reflection probes (buffer 5, 176-byte records; the volumes list)

For each probe in the tile's volume list (up to 128):

- weight: three axes of the pixel in the probe's box space, `saturate(|p| * scale + offset)`,
  times a strength (byte 72);
- parallax correction: the reflected ray against the probe's box (min of the slab exits, capped
  at 1e6), then from the probe's centre (bytes 108..124);
- the cube: image 11 (BC6H 256x256, 2048 layers: probe index at byte 76 times 8 plus the face),
  at mip `5 * (1 - gloss)`;
- weighted sum of colour and weight.

If the weights sum below 1, the global sky probe fills the rest: its box at constants 44..52,
its cube in image 12 (8 layers), same mip.

The specular strength comes from a cubic of gloss:
`g * ((-3.135 g + 7.611) g - 6.3832) + 1.9072`.

## 11. Light cards (buffer 6, 112-byte records; count c26)

Textured area lights facing the pixel (skipped when the plane test fails by 1e-4): a distance
falloff, a colour from a ramp (image 13, BC1 512x1 array, row by layer), a texture (image 14
BC6H, image 15 BC1, 32 layers) at a mip from the distance; composited front to back
(`sum += (1 - alpha) * card`).

## 12. Output (image 17)

`HDR = image 16 (what is already in the frame) + diffuse + specular (probes, sky, cards)`,
written as B, G, R, A with image 16's alpha.

## The native version

Order to port in, each checked against the game's with `ab_test = host_passes`:

1. the whole shader at once is needed (one dispatch), but sections can be stubbed by reading
   the game's inputs the same way;
2. **tile lists first** (sections 1-4): exact, since later passes read them;
3. then the G-buffer and sun (5, 6), lights (7, 8), ambient (9), probes (10), cards (11).

The interface (18 images, 7 buffers, push block) is the emulator's for this shader, so the
native shader declares the same bindings and runs on the game's pipeline layout (compute host
passes, `pass_replace.h`).

## 2026-11-26: on with effects_quality = enhanced, sun contact shadows

`tiled_lighting` is added to `host_passes` with `effects_quality = enhanced` (app_settings.cpp).
Compute host passes get specialization constant 0 = 1 when enhanced (`INFAMOUS_CONTACT_SHADOWS=0`
leaves it 0). With it, `tiled_lighting.comp` marches 14 steps from each sunlit pixel toward the sun
through the depth (12-80 cm, by camera distance; the inverse of constants 8..23 back to pixels),
for what the shadow map can't hold: pebbles, steps, grass bases, feet. An occluder counts when the
ray is 6 cm (+1.2% of the distance) or less behind it; nearer occluders shadow harder; faded out
from 35 m to 60 m. Steps are not dithered (the anti-aliasing isn't temporal).

RTX 5060, one run each, fps on screen at the second shot: forest save 79 game / 84 native / 83
native + contact; rooftop 105 / 93 / 102. Within run-to-run spread. The native lighting looked the
same as the game's in both saves.

## 2026-11-26: soft sun shadows (ps 0x9dc08a71, enhanced)

The near and middle cascades each draw a full-screen mask into the R8 sun shadow (P431, P435; the
far one is ps 0x624af48a, P439, left alone). Each cascade renders the whole 2048x2048 map first, so
there is no atlas. The game's filter is a fixed 5x5 texel tent of 16 bilinear compares. Decoded
(buffer 1 dwords): map matrix 32..47 (u, v, depth, w rows by column), size 100, texel 101,
strength 102/103 (`saturate(B102 * pcf + B103)`), fade with depth 48/49, cascade slab 52..55
(`saturate(B54 (d - B52)) * saturate(B55 (d - B53))`), normal offset `mix(B104, B105,
saturate(B50 d + B51))` times w, flipped for translucent pixels by the sign of -dot(buffer 0
dwords 20..22, n). Position: interpolated attribute 1 + depth * buffer 2 dwords 24..27.

`sun_shadow_mask.frag` (used in place of the translation 0xefc2c92f0432f1f5 by
`GetOwnGameShader`, enhanced only; `INFAMOUS_SOFT_SHADOWS=0` keeps the game's) does the same with
percentage-closer soft shadows: 12 taps over 12 texels find what is in front toward the sun and how
far (compare result picks them, the raw depth gives the distance; lit or fully shadowed pixels
stop there), then a Vogel disk of 12 compares (under 3 texels) or 20, radius = distance in cm x
0.016 in texels, 1.25-11. Disks turn by a 4x4 ordered pattern. Hard at contact, soft away from it,
the same width on both cascades.

Forest save, RTX 5060, 5 windows of 10 s per run, alternating: off 81.8 / 75.2 fps, on 76.1 /
77.0. The first version (16 + 32 taps) cost ~7% there; this one is within run-to-run spread.

## 2026-11-26: the far cascade soft too; the search by gathers

- The far cascade's mask (ps 0x624af48a, P439) has the same interface and constants as the near
  and middle ones' (a 3x3 tent of 4 compares in place of 16), so `sun_shadow_mask.frag` is used for
  its translation 0x5bcb66e02ad3c8c0 too.
- GPU profile, rooftop with powers (`INFAMOUS_GPU_PROFILE=1`, times inflated by the profiler):
  the 12-tap search made the near/middle mask 280 us each (the game's 128-180) and the far one
  180 us. The search is now 8 gathers of 4 compares (the middle and 7 on the Vogel disk, 32
  texels); the depths are gathered only where some compares pass and some don't. 198 us and
  137 us: about 0.2 ms a frame less. The forest's shadows look the same.
- The powers' sprite pass (ps 0x24dad4be) was 0.14-0.36 ms in the same run: variable-rate
  shading for it (planned 11-24) would save under 0.2 ms, so it is left for now.

## 2026-11-26: lamps and neon (enhanced)

Point, spot and box lights: the pool's falloff is `atten^2 * (1.6 - 0.6 * atten)` instead of
`atten^2` (same centre and edge, a wider, softer middle), and their diffuse wraps 0.2 past the
terminator. Shadowed spots keep the game's diffuse, since wrap would light past their shadow.
The rain grade (tonemap.frag `Weather`) also lifts dark tones in rain and eases its S-curve.

## 2026-11-26: rain grade brighter

tonemap.frag `Weather()`: in rain, exposure +18%, shadows lifted harder (power 1 - 0.30 rain),
and the S-curve almost flat (0.03 in full rain), so wet night streets no longer sink to black.

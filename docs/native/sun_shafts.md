# Sun shafts (P454-P457)

The occlusion behind the sun shafts, made at quarter size (480x270 at 1080p) after the scene's
first pass of transparent and decal draws (P451). P454 is made natively (`sun_shafts`); the rest
already were: P455 halves it into an R8 target (`copy_scaled`), P456 and P457 blur it across and
down (`bloom_blur`).

| Pass | Game ps | Host pass | Writes | Reads |
|------|---------|-----------|--------|-------|
| P454 | `0x4aa7c29f` | `sun_shafts` | 480x270 RGBA16F | full-size depth |
| P455 | `0xbb06bcb3` | `copy_scaled` | 240x135 R8 | P454 |
| P456, P457 | `0x6d29fb0f` | `bloom_blur` | 240x135 | P455, then P456 |

## P454

Constants (buffer 0, dwords 0-7): depth bias, depth scale, the sun's screen position (x, y), the
aspect ratio, a distance falloff, a depth cut and a depth range.

```
n     = fract(43758.547 * sin(2pi * fract((12.9898 x + 78.233 y) / 2pi)))   (pixel coordinates)
step  = 0.06 * (sun - uv)
p_i   = uv + (n + i) * step,  i = 0..15     (added one step at a time)
edge  = saturate(1 - 1000 * |p - saturate(p)|^2)
near  = saturate(1 - falloff * ((aspect * (sun.x - p.x))^2 + (sun.y - p.y)^2))
vis   = depth == 0 ? 1 : saturate(range / (scale * depth + bias) - cut * range)
out   = sum(near * vis * edge) / 16                                          (every channel)
```

The depth is sampled through the game's own sampler (point or bilinear, as it is set; anything not
clamped to the edge is left to the game).

## Checks

The model was compared with the decompiled game shader (transpiled line by line) in double
precision on 2000 random pixels, constant sets and depth fields with sky: identical. A changed
constant in the game's side is caught.

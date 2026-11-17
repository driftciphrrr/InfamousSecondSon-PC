# Anti-aliasing (P514-P516)

After the post passes the game anti-aliases the tonemapped picture in up to three passes: edge
detection and blend weights (P514), the blend with the neighbours (P515) and, in some settings,
a blend with the last frame along the motion vectors (P516). P516 is missing from the 11-17
trace at 1280x720.

| Pass | Game ps | Host pass | Writes | Reads |
|------|---------|-----------|--------|-------|
| P514 | `0xabc3c768`, `0x961c93ba` | `aa_edges`, `aa_weights` | the edges, then the weights, RGBA8 (two draws into the same surface) | the colour; then the edges with a 160x560 RG8 and a 64x16 R8 table |
| P515 | `0x947b9a11` | `aa_blend` | colour RGBA8, the motion's length R16F | the weights (P514), the motion vectors R16G16F, the colour |
| P516 | `0xa6d23116` | (the game's) | colour RGBA8 | the motion vectors, P515's two targets, last frame's colour and length |

## The edges (P514, first draw)

The vertex shader `0xb9758f18` gives the texcoords one texel left and up, one right and down,
and two left and up, by the step in its second buffer (dwords 16, 17); the pixel shader reads
only the picture, point sampled, and binds no buffer. The game's draw marks the edge pixels in
the stencil (the weights' draw tests it): the native pass binds the depth-stencil target and
takes its stencil test, ops, masks and reference from the draw's registers, for one face with
the depth untested and no stencil clear (other states are left to the game, logged). The first
version left the stencil out and so was never used in play (11-17).

```
d(n)      = the largest of |here - n| over r, g, b
edge left = d(left) >= 0.1,  edge top = d(top) >= 0.1;  neither: the pixel is discarded
most      = the largest channel difference to left, top, right, below, two left, two above
out       = (edge left and 2 d(left) >= most, edge top and 2 d(top) >= most, 0, 0)
```

Checked as P515 (export map applied): 20000 random pixels, about a tenth discarded, the same
result and the same discards; the edges swapped and a factor of 1.9 for 2 were caught.

## The weights (P514, second draw)

The draw tests the stencil aa_edges marked and reads the edges from the surface it writes; the
native pass reads them from a copy taken before it (the game's draw reads them as a feedback
loop). One bilinear sampler for the edges and the two tables. Buffer 0, dwords 12-19: the table
rows of the four lookups (column, row, the two diagonals; in sevenths), one texel across and
down, the target's size. The vertex shader `0x309ba975` gives the searches' starts (a quarter
texel out, an eighth across), their limits (32 texels on) and the pixel position; the host pass
makes them from the pixel position.

For a pixel with a top edge, two diagonal walks (up to 8 steps, while the bilinear edge reads
stay above 0.9), each pair of ends looked up in the table at its row; if neither finds a
diagonal, a walk left and right along the row, two texels a step, until the edge ends (below
0.8281) or a crossing edge appears, the ends refined from the 64x16 table, the distances rounded
to whole pixels, the corners checked against the edges a row below and two rows above (0.75 of
the nearer end), and the table looked up by the two ends' kinds and the distances' square roots.
For a pixel with a left edge (and no diagonal), the same up and down the column. Out: the row's
two weights, then the column's.

The translated shader carries the game's loops with wave-mask instructions (subgroup ballots);
each only keeps a pixel's own value from the step its loop ended on, which the host shader takes
directly.

Checked: the decompiled game shader (its wave-mask instructions run as a one-pixel wave) and the
host shader, both translated mechanically to Python, on 3000 random 32x32 edge grids (straight
runs and staircases among them; 2645 with weights), the tables replaced by fixed functions: the
same result. The wrong corner weight and the wrong table row for the column were caught.

## The blend with the neighbours (P515)

Inputs: the pixel shader's buffer 0, dwords 16 and 17 (one texel across and down); three samplers,
bilinear (the weights), point and bilinear (the motion vectors and the colour by turns), clamped
to the edge. The vertex shader `0xbc467d9c` passes the full-screen triangle's texcoord on, with the
texcoords one texel right and one texel down; the host pass makes those from the pixel position.

```
here  = weights(uv); right = weights(uv + (dx, 0)).w; below = weights(uv + (0, dy)).y
sum   = here.x + right + below + here.z
sum < 1e-5:  colour and motion as they are at uv (point), length = |motion|
otherwise:   across = max(right, here.z) > max(here.x, below)
             ahead  = uv + (dx * right, 0)   or (0, dy * below)    with weight right or below
             behind = uv - (dx * here.z, 0)  or (0, dy * here.x)   with weight here.z or here.x
             colour = sRGB(mix in linear light of the two bilinear fetches, by the weights)
             motion = the same mix of the motion vectors; length = |motion|
out: target 0 the colour and the length, target 1 the length
```

The colour is converted with the exact sRGB curves (2.4 power above 0.04045, 12.92 below
0.0031308), and a pixel without weights keeps its colour bit for bit.

Checked: the decompiled game shader and the host shader, both translated mechanically to Python,
on 20000 random pixels (a quarter without weights) with random weights, motion and colour, the
host shader's output put through the export maps the game's targets have (B, G, R, A and R): the
same result. Two deliberate slips (the motion's weights swapped; the wrong weight behind
downward) and the channel order of the first version were caught.

The decompiled shader comes from the emulator's SPIR-V cache, whose shaders already have the
targets' export swizzle built in (`export.cpp`): its outputs are in the target's channel order,
not the order the game's shader exports. The first version took them as the latter and applied
the export map again, which swapped red and blue in play (11-17).

Host passes writing two targets: `FullscreenPass` takes a second target's format in `Get` and
the second target in `Draw`.

# Texture packs: larger or smaller textures

The emulator can load a texture in place of the game's own when the texture's data matches. The
replacement can be the same size as the game's texture, larger (2x or 4x a side, for sharper
surfaces close up) or smaller (1/2, 1/4 or 1/8 a side, for speed: less memory read per sampled pixel).
`tools/texture_pack.py` makes such a pack from dumped textures.

## 1. Dump the textures

Set `dump_textures = true` under `[Advanced]` in `%LOCALAPPDATA%\InfamousSecondSon\settings.ini`, or
start the game with `INFAMOUS_DUMP_TEXTURES=1`. Play through the areas you want covered. Each
texture the game loads is written once to `%LOCALAPPDATA%\InfamousSecondSon\Engine\textures\dump\`:

- `<hash>_<W>x<H>_<format>.dds`: all the texture's mips, in its own format;
- `<hash>_<W>x<H>_<format>.png`: its first mip, to look at. The tool upscales from this file.

The hash is XXH3-64 of the texture's bytes in guest memory, and `W x H` is the game's size.
Textures over 2048 a side aren't dumped. The frame-dump hotkey writes every texture of the
current frame to its own folder; you can feed that folder to the tool too.

Turn dumping off again afterwards, because it costs time while playing.

## 2. Make the pack

```powershell
python tools\texture_pack.py --scale 2
```

The tool reads `textures\dump\` and writes to `textures\replace\` by default. Use `--in` and
`--out` to pick other folders. Other options:

| option | |
|---|---|
| `--scale 2`, `4` | larger: quality pack |
| `--scale 1/2`, `1/4`, `1/8` | smaller: performance pack |
| `--esrgan <exe>` | Real-ESRGAN to use, if it isn't on PATH or in `tools\bin\` |
| `--texconv <exe>` | DirectXTex `texconv` to use, if it isn't on PATH or in `tools\bin\` |
| `--no-ai` | Lanczos only |
| `--ai-all` | also send linear (data) textures to Real-ESRGAN |
| `--min-size 64` | leave out textures smaller than this a side |
| `--only <hash> ...` | pack only these textures |
| `--force` | write over files already in the output folder |

**Larger.** The tool builds the new top level, or two levels for 4x, from the dump's `.png`. It
compresses them in the texture's own format and then appends the game's own levels unchanged.
The texture therefore looks exactly as before wherever the game draws it at its own size or
smaller. Only close-up and magnified surfaces show the new levels. The upscaler depends on the
format (see below):

- If `realesrgan-ncnn-vulkan` is found (on PATH, in `tools\bin\` with its `models\` folder, or
  given with `--esrgan`), the tool uses Real-ESRGAN for colour art. Otherwise it uses a Lanczos
  resize and **says so when it starts**.
- If `texconv` is found, it compresses the new levels. Otherwise the tool's own encoders do it
  (BC1, BC3, BC4, BC5, and BC7 mode 6). They are slower, and lower in quality than texconv's BC7.
  BC2 needs texconv.

The image is wrapped around its edges before it is enlarged, so textures that tile stay
seamless.

**Smaller.** The tool drops the dump's top levels and keeps the rest exactly as they were. Nothing
is compressed again. The dump must have those levels. A smaller pack doesn't save video memory yet: the game-sized
image is still kept (see below), so the gain is texture bandwidth when sampling.

## 3. Install

Put the files in `%LOCALAPPDATA%\InfamousSecondSon\Engine\textures\replace\` (the tool's default output),
**keeping the dump's file names**. The `<W>x<H>` in a name tells the emulator which size of
texture the file replaces. The game reads the folder when it starts. The log then shows:

```
... texture replacements in ...\textures\replace (N of another size)
Replaced texture 1a2b...  512x512 with 1a2b..._512x512_Bc7SrgbBlock.dds at 1024x1024 (11 levels, 2x)
```

To remove a pack, delete its files.

## Which textures an upscaler really improves

An upscaler can only guess at detail the game's artists never made. Here is how much that guess
helps for each kind of texture:

- **Colour art** (albedo, diffuse, decals; the sRGB BC1, BC3 and BC7 formats): this is where
  Real-ESRGAN helps. Edges get sharper and there is plausible fine grain on brick, concrete,
  fabric and signs. It can't add detail that isn't hinted at, such as legible small text. On
  noisy or heavily compressed sources it can paint in waxy or over-sharpened patterns, so look
  at the results.
- **Normal maps** (BC5): an AI upscaler trained on photos produces wrong normals here. The tool
  uses Lanczos and then fixes the vectors' length. The result is smoother but not more detailed.
- **Data maps** (BC4, and linear BC1, BC3 and BC7: masks, roughness, specular, packed
  channels): every channel is a value, not a colour. Invented "detail" there is simply wrong
  values. The tool uses Lanczos (pass `--ai-all` to override).
- **UI, fonts, button prompts**: these are mostly uncompressed RGBA, which the tool doesn't
  enlarge. The UI is drawn at screen size, so an upscale wouldn't help it anyway.
- **HDR (BC6H), signed formats, render targets, video frames, shadow maps, anything the GPU
  writes**: these are never packed. The emulator only takes pictures of another size for
  block-compressed colour textures that the game loads from memory.

**What that means for this game.** A 200 s dump from the start of the game had about 2300
textures:

- only about 30 sRGB (BC1);
- no BC7 at all;
- about 500 BC1/BC3 UNORM, 175 BC5 and 520 BC4;
- about 950 R8/R8G8, which are never packed.

The game seems to keep much of its albedo in UNORM formats. The tool can't tell those apart from
data maps by format, so with the default settings Real-ESRGAN would only run on the few sRGB
textures. Pass `--ai-all` to send the UNORM BC1/BC3 textures through it too. Check the results,
because that also runs it on any masks among them. For most of this game, a pack mostly adds
sharpness close up, not new detail. The tool's BC7 encoder was only tested on synthetic
pictures, since the game has no BC7.

A 2x pack adds four times the video memory of every texture it covers, and 4x adds sixteen times.
Start with the textures you can see up close, using `--only`.

## How it works in the emulator

`TextureReplacer` (`src/render/texture_cache/texture_replacer.cpp`) works like this:

- It matches a file by hash and by the size in its name. Only textures of a size that some
  file names are hashed when they load, so a pack costs nothing for other textures.
- A replacement of the same size is uploaded into the texture itself, as before.
- A replacement of another size gets an image of its own (`Image::scaled`). The game's data is
  still uploaded to the game-sized image, which the cache uses for everything except sampling:
  copies, render targets, storage, dumps and readback. The first use of any other kind switches
  the texture back to the game's image, and the next upload of new data chooses again. The
  emulator logs no message when that happens.
- Views translate the game's mip levels: game level *i* is level *i + log2(scale)* of the
  picture. A view of the game's first level starts at the picture's first level, so a larger
  picture's extra levels are used. A view's minimum LOD moves by the same amount.
- The samplers are left as they are. Mip selection is computed from the picture's own size, so
  the GPU picks the same detail per screen pixel as before, with the extra levels on top. A
  sampler's LOD clamps count from the first level, so on a larger picture they allow slightly
  more detail, and on a smaller one slightly less, than the game asked for. Neither shows wrong
  data.
- It limits these to block-compressed 2D colour textures with one layer. Shaders that read
  texels by coordinate (`texelFetch`, `textureSize`) would see the other size, and that's what
  data textures and render targets are read with.
- Packs only apply at the **High** and **Epic** texture settings. At Low and Medium the cache
  leaves the top mips out (`host_mip_drop`), and the replacer skips those textures.
- Pack files are read from disk when used and not kept in memory. The texture cache's cleanup
  budget counts the game's size, not the picture's.

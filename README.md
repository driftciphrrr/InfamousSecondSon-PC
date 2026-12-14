<!--
SPDX-License-Identifier: GPL-2.0-or-later
-->

<div align="center">

# inFAMOUS Second Son: PC

### A hybrid PC port of Delsin's PS4 classic.

[![Join the Discord](https://img.shields.io/badge/Discord-Join%20the%20community-5865F2?style=for-the-badge&logo=discord&logoColor=white)](https://discord.gg/pS6EqkTq)
[![License: GPL-2.0-or-later](https://img.shields.io/badge/License-GPL--2.0--or--later-blue?style=for-the-badge)](LICENSE)
[![Platform: Windows](https://img.shields.io/badge/Platform-Windows%2010%20%7C%2011-0078D6?style=for-the-badge&logo=windows&logoColor=white)](#getting-started)
[![Renderer: Vulkan](https://img.shields.io/badge/Renderer-Vulkan-AC162C?style=for-the-badge&logo=vulkan&logoColor=white)](#under-the-hood)

**[Join the Discord](https://discord.gg/pS6EqkTq)** · [Features](#features) · [Enhanced effects](#enhanced-power-effects) · [Getting started](#getting-started) · [Building](#building-from-source) · [Contributing](#contributing)

</div>

---

This is a **hybrid port**: the original PS4 game files run on a dedicated compatibility engine, not
a rebuilt PC executable. The game's x86-64 code runs directly on your CPU, while the engine
provides the PS4 system libraries the game calls, recompiles its shaders and turns its GPU work into
**Vulkan**. On top of that sit the things a PC version should have: real mouse aim, modern
upscalers, frame generation and a full settings menu.

> [!IMPORTANT]
> **No game files are included.** You need your own decrypted dump of the game
> (**CUSA00004** or **CUSA00223**).

## Features

### Enhanced power effects

A new **Power Effects: Enhanced** mode redraws Delsin's powers for PC:

- **Fire** that rises and licks, coloured by its heat.
- **Smoke** with real relief that rolls and turns over.
- **Neon, Video and embers** that move and shimmer.
- **Softer bloom** that no longer floods the scene, and **finer sun shafts**.

Prefer the PS4 look? Set it to **Original**.

### Graphics beyond the PS4

| Setting | What it does |
|---|---|
| **Graphics Preset** | From **Original** (exactly as on PS4) to **Epic** (everything pushed past it), or any custom mix. |
| **Shadow Quality** | Up to **8192** sun shadows and **4096** lamp shadows, and every object casts a shadow (PS4: 2048). |
| **Texture Quality** | **Epic**: AI-enlarged textures with 16x anisotropic filtering on every surface. Changes instantly. |
| **Reflection Quality** | Sharper, longer screen-space reflections on wet streets, water and glass. |
| **Level of Detail** | Buildings, props and lights keep their detail a quarter farther away, with less pop-in. |
| **Colour Grading** | **Original**, **Vivid** (richer colour) or **Cinematic** (deep contrast, cool shadows, warm highlights). |
| **Image Sharpening** | Crisper textures and edges in the final picture. |
| **Texture packs** | Make your own sharper (2x / 4x) or lighter (1/2 to 1/8) textures. See [the guide](docs/TEXTURE_PACKS.md). |

### Upscaling and frame generation

- **NVIDIA DLSS / DLAA**, with a choice of DLSS models (the newer transformer models included).
- **AMD FSR 3.1.5** and **FSR 4**, plus FSR 1 with sharpening for any GPU.
- **DLSS Frame Generation** and **FSR Frame Generation**.
- **NVIDIA Reflex** for lower input latency.
- **Render Resolution** slider for slower graphics cards.

### True PC controls

- **1:1 mouse aim**: the mouse turns the camera directly, with none of the stick's curve,
  acceleration or aim assist. Sensitivity is set in degrees per 100 pixels.
- **Fully rebindable** keyboard, mouse and controller.
- **Controllers**: DualShock 4 and DualSense with the game's own glyphs and their real touchpad;
  Xbox and other pads with Xbox prompts.

### A real PC settings menu

A dedicated **PC Graphics, PC Display and PC Controls** menu, right inside the game.
It shows which changes apply at once and which need a restart.

### Display

- **Windowed**, **borderless** or **exclusive fullscreen**, at any resolution.
- **Frame Rate Limit** with even frame pacing, or **Unlimited**.
- **V-Sync** options: Mailbox, Fifo and Immediate.
- Built-in **FPS counter** with frame time.

### Rendering rebuilt for PC

Some of the game's render passes have been rebuilt from scratch for PC, including ambient occlusion,
screen-space reflections, sun shafts, fog and shadows. The rest still runs through the
compatibility engine. Notes on how each pass works are in [`docs/native/`](docs/native).

### Easy to start

The launcher finds your game folder on first start and remembers it. Your saves, settings and
controls are kept in one place.

## Getting started

1. Build the game (see below), or grab a build from the **[Discord](https://discord.gg/pS6EqkTq)**.
2. Start `InfamousSecondSon.exe`.
3. The first time, choose the folder of your game dump: the one with `eboot.bin` and `sce_sys`.
4. Play.

Settings, saves, controls, screenshots and logs all live in `%LOCALAPPDATA%\InfamousSecondSon`.
Every option is listed in [app/README.md](app/README.md#settings).

> [!TIP]
> Something not working? Post your `Logs\InfamousSecondSon.log` in the
> **[Discord](https://discord.gg/pS6EqkTq)**. It is the fastest way to get help.

## Building from source

Needs **Visual Studio 2022 or newer** with the C++ workload and its **clang-cl** component.

```bat
git clone https://github.com/driftciphrrr/InfamousSecondSon-PC.git
cd InfamousSecondSon-PC
build.bat
```

The exe lands in `Build\release\InfamousSecondSon.exe`.

## Under the hood

| Path | What it is |
|---|---|
| [`app/`](app) | The game app: entry point, launcher, settings, game folder lookup. |
| [`src/`](src) | The engine: loader, PS4 system libraries, shader recompiler and Vulkan renderer. |
| [`docs/native/`](docs/native) | Notes on how the game's rendering works: lighting, fog, reflections, AO and more. |
| [`tools/`](tools) | Helper scripts, including the texture pack maker. |

The engine started from the [shadPS4](https://github.com/shadps4-emu/shadPS4) emulator and has been
rebuilt around this one game.

## Contributing

Bug reports, testing on different hardware, and pull requests are all welcome.
Come talk about it on the **[Discord](https://discord.gg/pS6EqkTq)** first, so work isn't done twice.

<div align="center">

### Join the community

**[discord.gg/pS6EqkTq](https://discord.gg/pS6EqkTq)**

Builds, help, progress updates and screenshots.

</div>

---

## Licence

GPL-2.0-or-later. See [`LICENSE`](LICENSE) and [`LICENSES/`](LICENSES). The copyright of each file is
listed in its header.

*inFAMOUS* and *inFAMOUS Second Son* are trademarks of Sony Interactive Entertainment. This is an
unofficial fan project. It is not affiliated with or endorsed by Sony Interactive Entertainment or
Sucker Punch Productions, and it includes no game content.

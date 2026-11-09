# inFAMOUS Second Son (PC)

A Windows build of *inFAMOUS Second Son* (CUSA00004 and CUSA00223). The game's own x86-64 code runs
natively on the CPU; there is no CPU emulation. The PS4 system libraries the game calls are
provided by the engine in `src/`, and the GPU command stream is turned into Vulkan.

No game files are included. You need your own decrypted dump of either supported serial.

## Layout

| Path | What it is |
|---|---|
| `app/` | The game app: entry point, settings, game folder lookup, Windows process setup, icon and version resource. |
| `src/` | The engine (loader, HLE system libraries, shader recompiler, Vulkan video core), built as the `infamous_engine` object library. |
| `build.bat` | Builds `InfamousSecondSon.exe`. |

The app links the engine in; there is no separate emulator executable.

## Building

Needs Visual Studio 2022 or newer with the C++ workload and its clang-cl component.

```bat
build.bat
```

The result is `Build\release\InfamousSecondSon.exe`. `build.bat <folder>` builds somewhere else.

## Running

Start `InfamousSecondSon.exe`. The first time it asks for the folder of your game dump (the one
with `eboot.bin` and `sce_sys`) and remembers it. It accepts CUSA00004 and CUSA00223, and can
resolve a CUSA folder or its parent automatically. The `--game` option accepts either that folder
or its `eboot.bin`.

Everything the app keeps is in `%LOCALAPPDATA%\InfamousSecondSon`:

| Folder / file | What's in it |
|---|---|
| `settings.ini` | All settings |
| `Saves` | The game's save slots (`infamousssAuto0`, ...) |
| `Controls` | Keyboard, mouse and controller bindings |
| `Screenshots` | F12 and screenshot key captures |
| `Logs` | `InfamousSecondSon.log` and frame traces |
| `Cache` | Shader and pipeline caches (safe to delete; rebuilt on start) |
| `Engine` | Internal files you never need to open |

Older layouts (`system`, `saves\1000\savedata\...`, `input_config`) are moved into this one on the
first start. On the first start after the move from `%APPDATA%\InfamousSecondSon`, settings,
controls and this game's saves are copied over; the old folder is left as it was.

## Settings

`settings.ini` is written the first time the game runs, with every option and the values in
effect. Change it and restart the game.

| Key | Values |
|---|---|
| `display_mode` | `Windowed`, `Borderless` (recommended) or `Fullscreen` |
| `window_width`, `window_height` | Window size when windowed |
| `present_mode` | `Mailbox` (recommended), `Fifo` (vsync) or `Immediate` |
| `fps_limit` | Frame rate cap, paced evenly; `0` for none. Pick one that divides the display's refresh rate. |
| `vblank_frequency` | `auto` follows the active display refresh, or set a fixed value from 30 to 360 Hz. |
| `show_fps` | `true` / `false` |
| `fsr`, `sharpening` | FSR 1 upscaling to the window and its sharpening |
| `hdr` | HDR output on displays that have it |

Under `[Advanced]`, these can be added:

| Key | Values |
|---|---|
| `mouse_aim` | `true` (default): the mouse turns the camera 1:1, past the stick's curve and aim assist; `false`: it tilts the right stick as before |
| `mouse_aim_sensitivity` | Degrees the camera turns per 100 pixels of mouse movement (default `5.12`) |
| `key_icons` | `true` (default): keyboard and mouse icons in the game's button prompts while you use them, the PlayStation ones once a controller is used |
| `controller_speaker_volume` | Percent (default `25`) for sounds a PS4 plays on the controller's own speaker (ringtone, spray-can rattle) |

The 1:1 mouse aim, the button icon texture and the save dialog and controller fixes come from
axylpup's inFAMOUS Second Son build (GPL-2.0-or-later).

## Smoothness

What the app does so that frames come evenly:

- **Shaders.** Shaders and pipelines are kept on disk once built, and the ones seen before are
  built while the game loads. A shader met for the first time is translated, and its pipeline
  compiled, on background threads; its draws are skipped for the frame or few that takes, instead
  of the game stopping for it. The driver's compiled pipelines are kept too
  (`shader\driver_pipelines.bin`), so they aren't compiled again on the next launch or after an
  update of the app.
- **Presenting.** Frames are presented on a thread of their own and from a queue of their own,
  so when the driver blocks in present (as it does every few seconds on laptops whose display is
  driven by the integrated GPU) only that frame is late; the game and its GPU work carry on.
- **Windows.** Timers wake on time (1 ms resolution and high resolution waitable timers), the
  process is exempt from power throttling, the frame pacing thread runs in the multimedia
  scheduler's "Games" class, the threads a frame waits on stay on the performance cores, and on
  laptops with two GPUs the dedicated one is used.
- **Draws.** Draw recording runs on its own thread, apart from the thread that reads the game's
  GPU commands (`draw_thread = true` under `[Advanced]` in `settings.ini`). With
  `front_lookup = true` as well, the thread reading the commands also finds each draw's pipeline,
  so the recording thread only binds and records (experimental, off by default).

Each of these can be turned off for testing with an environment variable set to `1`:
`INFAMOUS_SYNC_TRANSLATE`, `INFAMOUS_SYNC_COMPUTE`, `INFAMOUS_SYNC_PRESENT`, and
`INFAMOUS_DRAW_PIPE=0`.

## License

GPL-2.0-or-later (see LICENSE). The copyright lines at the top of each source file name its
authors.

# fable-nx

<p align="center">
  <img src="hero.png" />
</p>

**Fable: The Lost Chapters** (original Xbox, 2005) on the **Nintendo Switch**, statically recompiled from the Xbox
executable into a native ARM64 homebrew program (`.nro`). No emulator: the game's x86 code was translated to C++ ahead
of time, and a runtime stands in for the Xbox kernel, Direct3D 8 (drawn with **deko3d**, the Switch's own low level
graphics API), DirectSound and the controllers.

> [!IMPORTANT]
> This repository contains **no game files and no code generated from them**. You need your own legally obtained
> copy of *Fable: The Lost Chapters* for the original Xbox (title ID `4D5300D1`, XDK 5849), and you copy its files to
> the SD card once: see [Installing](#installing). The recompiled code is generated on your own PC from your own XBE.

## Status

| Area | State |
|---|---|
| Boot, intro, title menu | ✅ |
| Loading a save from the title menu, Oakvale | ✅ |
| Saving by hand, loading a save from the pause menu | ✅ (since v0.4.1). The screen stays black for a few seconds, see [How it works](#how-it-works) |
| The hero's skin and face | ✅ (since v0.4.1, black before) |
| The sun's glow | ✅ (since v0.4.2 with deko3d, the default renderer; it shone through the ground and walls before) |
| Going from one region to the next | ✅ on the one way tested (cliff path to the Abandoned Road). See [Loading](#loading) |
| Pause menu, the game's own Options | ✅ |
| **Switch Settings** in the title menu and the pause menu | ✅ (Display, Performance, Controls) |
| Performance | On a Switch in handheld mode, in Oakvale: a steady 30 fps with the 30 FPS setting, about 42 to 44 fps with the 60 FPS setting. See [Measured on a Switch](#measured-on-a-switch) |
| All other regions, fights, the whole story | Not tested yet |
| Xbox Live | ❌ (network is stubbed: link down) |
| Tested on | A Switch in handheld mode (start, movies, loading, the first minutes in Oakvale) and the Eden emulator. Docked mode and long sessions are not tested yet |

## How it works

```
 default.xbe (x86, your copy)
      │  xbe_symbols  ── finds the XDK library functions the runtime replaces (signatures for XDK 5849)
      │  xbe_recomp   ── decodes every function (Zydis) and writes it as C++ (64 files, ~100 MB)
      ▼
 game/generated/game/*.cpp ──┐
 sdk/runtime  (Xbox kernel, D3D8, DirectSound, XAPI, render thread)
 switch/      (libnx host: deko3d renderer, audio renderer, HID input, threads, clocks)
      │  devkitA64 GCC, -O2, statically linked
      ▼
 fable.nro  (ARM64, runs on Horizon via the homebrew loader)
```

**Recompiled game code.** Every x86 instruction becomes C++ that operates on an `X86Context` (registers, flags, x87
stack) and on a 4 GB guest address space. The address space is reserved with `virtmemFindAslr` and backed lazily in
1 MB blocks through code memory (`svcCreateCodeMemory` / `svcControlCodeMemory`). Every recompiled function is
replaceable: hooks and HLE functions override them by name.

**Xbox kernel.** Threads (pthreads), events, timers, DPCs and APCs, files (SD card, or a disc image), memory, crypto
and the EEPROM are implemented in `sdk/runtime/kernel`. Files opened for asynchronous I/O report `STATUS_PENDING` as
the console's do.

**Direct3D 8.** The XDK functions that matter (draws, state, shaders, surfaces, push buffers) are replaced at the API
level. Raw NV2A commands the game writes itself, for example the vertex shader constants of its skinning, are read
back from the push buffer. The title thread records every draw for a **render thread**, which translates it:
- **Shaders:** NV2A vertex programs and register combiners become HLSL. HLSL is compiled with glslang to SPIR-V,
  SPIRV-Cross turns that into GLSL, and **uam** (deko3d's shader compiler, built into the program) produces DKSH.
  Compiled shaders are cached on the SD card (`shadercache/`).
- **Resources:** textures are swizzled and uploaded, render targets and depth buffers become deko3d images.
- **Drawing:** command lists are recorded into deko3d command buffers, three frames in flight, and presented
  through a deko3d swapchain.

**Loading a save from the pause menu** restarts the console on the Xbox: Fable leaves a note for itself and launches its
own image again. `switch/relaunch.cpp` does the same through the homebrew loader: it ends every thread, gives all memory
back and has the loader run `fable.nro` again. With a loader that cannot do that, the game closes, and the save is loaded
the next time you start it.

**DirectSound** is mixed in software (Xbox ADPCM, streams, mix bins) and played through libnx's audio renderer.
XMV videos and the WMA decoder run as recompiled game code; the color conversion of the videos is rewritten for ARM (NEON).

## Performance on the Tegra X1 (Switch V1)

Details and switches in **[GRAPHICSMODS.md](GRAPHICSMODS.md)** . In short:
- **Threads on all three application cores.** libnx would put every thread on core 0. Game threads prefer core 0,
  the render thread has core 1 to itself, audio and shader compilation run on core 2.
- **CPU at its official 1785 MHz boost clock** while the game runs (restored on exit).
- **Fast vertex copy:** a draw's vertices are copied at once, so the game does not wait for the render thread.
- **Geometry cache:** unchanged vertex and index data is drawn from a GPU copy (verified byte for byte) instead of
  being uploaded every frame.
- **Less work per draw:** constants equal to the last draw's are reused, and only render states and vertex constants
  that changed are sent.
- **GPU Boost:** in handheld mode the GPU runs at 460 MHz instead of 307 MHz ([what it is](#performance)).
- **Less work for the GPU:** hidden pixels are rejected before they are shaded, and render targets are stored in the
  GPU's compressed layout.
- **Often used game code lies together** in the program, so the CPU's caches hold it.
- **Internal resolution** of 640x480 (1x, 480p), 1280x720 (1.5x, 720p) or 1280x960 (2x, 960p), **frame rate** limit of 30 or 60 FPS.

Resolution, frame rate, GPU Boost and the options for vertices, constants, geometry and states can be switched in the game: [Switch Settings](#switch-settings-in-the-game).

### Measured on a Switch

Handheld mode, CPU at 1785 MHz, GPU Boost on. The hero stands at the same spot in Oakvale, in front of the tavern, for
about 30 seconds per row (25. and 26.12.2026, 720p on 28.12.2026). **Locked** is Framerate = 30 FPS, **unlocked** is Framerate = 60 FPS: this place never reaches 60, so there the console simply runs as fast as it can.

| Resolution | Framerate setting | Frame rate | 99 % of the frames within | GPU time a frame | Limited by |
|---|---|---|---|---|---|
| **1x** (640x480) | 30 FPS (locked) | 30 fps | 34 ms | 7.0 ms | the lock |
| **1x** (640x480) | 60 FPS (unlocked) | 43 to 44 fps | 31 ms | 6.3 ms | the CPU |
| **1.5x** (1280x720) | 60 FPS (unlocked) | 43 fps | 30 ms | 17.7 ms | the CPU |
| **1.5x** in 4:3 (960x720) | 60 FPS (unlocked) | 44 fps | 30 ms | 12.7 ms | the CPU |
| **2x** (1280x960) | 30 FPS (locked) | 30 fps | 34 ms | 21.5 ms | the lock |
| **2x** (1280x960) | 60 FPS (unlocked) | 42 fps | 32 ms | 22.5 ms | GPU and CPU |
| **2x**, GPU Boost off | 60 FPS (unlocked) | 29 fps | 36 ms | 32.8 ms | the GPU |

| 1x, unlocked | 1.5x, unlocked | 2x, unlocked |
|---|---|---|
| ![Oakvale at 1x, 44 fps](images/oakvale-native.jpg) | ![Oakvale at 1.5x, 43 fps](images/oakvale-720p.jpg) | ![Oakvale at 2x, 42 fps](images/oakvale-2x.jpg) |

With **Frame Generation** (optional, needs your own `Lossless.dll`) at 1.5x or 2x: the game runs at 30 fps, 60 pictures a second
are shown.

![Oakvale at 2x with Frame Generation, 60 pictures a second from 30 fps](images/oakvale-frame-generation.jpg)

- **60 fps** is reached in the menus. Quieter places are in between: 48 fps at 2x at the start of the lane into Oakvale.
- At 30 FPS the frames are evenly spaced: 99 % of them within 34 ms. Changing scenes can still cost a single long frame.
- A place seen for the first time can stutter for a moment while its shaders are compiled; they are kept on the SD card.
- Not measured: docked mode, regions other than Oakvale and the two under [Loading](#loading), fights.

### Loading

Handheld mode, 2x, 30 FPS setting, Frame Generation on. The same save and the same button presses each time: load the
save on the cliff path, walk to the Abandoned Road, start the quest there (29.12.2026, one run per value).

| | Before | v0.4 |
|---|---|---|
| Loading the save, until the game runs smoothly | about 22 s | **about 13 s** |
| ... of that, waiting for files | 10.1 s | **0.8 s** |
| Entering the region: waiting for 97 files | 2.8 s | **0.2 s** |
| Entering the region: loading picture waits for textures | 2.5 s | **0.7 s** |
| Entering the region: picture stands still, first time | 1.5 s | **1.0 s** |
| Entering the region: picture stands still, second time | 0.7 s | **0.3 s** |
| Slowest 10 seconds around it | 14 fps | **22 fps** |
| Standing on the Abandoned Road afterwards | 29.3 fps | 29.7 fps |

"Before" is v0.3 with the crash fix of v0.4. For the first three rows it is v0.4 with only the change to the file waits
switched off.

Two loops of the game waited longer than they had to: see `game/src/game/file_wait.cpp` and `game/src/game/region_wait.cpp`.

## Building

Everything runs on Windows.

### 1. Tools
- **Visual Studio 2022 Build Tools** with "Desktop development with C++" and "C++ Clang tools for Windows" (Clang,
  CMake, Ninja, Windows SDK). They build the recompiler.
- **devkitPro** with `switch-dev`, `deko3d`, `uam`, `switch-zlib`, `switch-libzstd`, `switch-libexpat`, and in its
  MSYS2: `cmake ninja bison flex` (MSYS2's own `cmake` and `ninja`, not the ucrt64 ones).
- **Python 3** with `mako` (`python -m pip install --user mako`).
- `third_party/`: `zydis` (v4.1.1, with submodules) and `sdl3` (3.4.16) are git submodules. Clone with
  `git clone --recursive`, or run `git submodule update --init --recursive` afterwards.
  `uam/generated/` is produced by `third_party/uam/tools/generate.sh` (bison, flex and the mako script). Without it,
  CMake reports "Cannot find source file …/generated/…".

> [!NOTE]
> The devkitPro MSYS2 puts a `cmd` script on the PATH. Call Windows' own `cmd.exe` as `$env:ComSpec` from PowerShell.

### 2. The game
Put your `default.xbe` with its `Data` and `Media` folders into `game/assets/` (a junction to your dump works). Never commit them.

### 3. Recompiler tools and the recompile
```powershell
& $env:ComSpec /c tools\build_tools.cmd
```
```powershell
cd game; ..\build-tools\xbe_recomp.exe config\game.toml --xdk ..\sdk\xdk
```
`config/game.toml` is part of this repository and holds hand-made entries marked `# by hand`: symbols the signatures
miss, extra function entries and the write combined `[[hook]]`. **Do not regenerate it with `xbe_symbols`**, which
would drop them. For a fresh config:
`xbe_symbols assets\default.xbe ..\sdk\xdk --out <other file>`, then merge the result by hand.

### 4. The NRO
In the devkitPro MSYS2 shell:
```bash
JOBS=12 ./switch/build.sh            # build-switch/fable.nro
TARGET=fable_host_check ./switch/build.sh   # only the runtime and host, without the recompiled code
VERBOSE=ON ./switch/build.sh         # every log level
```
A full build takes about 5 minutes with 12 jobs. Lower `JOBS` if GCC runs out of memory.

### 5. Put it on the SD card
Copy `build-switch/fable.nro` and `switch/fable-settings.toml` to `sdmc:/switch/fable/` and add your game files: see
[Installing](#installing).

## Installing

### Switch (Atmosphère)
```
sdmc:/switch/fable/fable.nro
sdmc:/switch/fable/fable-settings.toml     (optional; without it the defaults apply)
sdmc:/switch/fable/game/default.xbe        <- from your disc
sdmc:/switch/fable/game/Data/...           <- from your disc
sdmc:/switch/fable/game/Media/...          <- from your disc
```
- **Copy your game files once.** The port needs `default.xbe` and the folders of **your own disc** in `game/`. Updates
  of the port only replace `fable.nro`. If the files are missing, the port says so at start and names the folder. They
  are only read, never changed.
- **Languages:** the game takes the language of the console if your disc has it (`Data/lang`), else English. To pick one,
  set `language = "french"` (or `english`, `german`, `spanish`, `italian`, ...) in `fable-settings.toml` and restart. The
  first start in a new language takes longer. Checked on the Switch: the European disc (English, French) in French and
  the German disc (English, German) in German. Other discs run if their program is the same build, otherwise the port says
  at start that it cannot run them.
- An `.iso` of the disc in `game/` is meant to work as well, but is not tested with Fable yet. FAT32 cards hold files up
  to 4 GB only.
- Start it in **title mode**: hold **R** while starting any installed game, then pick Fable in the homebrew menu.
  Applet mode (album) does not have enough memory.
- **Frame Generation (optional):** put `Lossless.dll` from **your own copy** of
  [Lossless Scaling](https://store.steampowered.com/app/993090/Lossless_Scaling/) at
  `sdmc:/switch/fable/lsfg/Lossless.dll` (or `sdmc:/config/lsfg/Lossless.dll`), then switch it on under
  **Switch Settings → Display**. The DLL is only read, never run, and is not part of this repository or its releases:
  please do not share it, nor the shader cache made from it (`lsfg/deko3d/`). Checked with version 3.2.2.
- For a forwarder, pick the **39-bit** address space: the game reserves 4 GB of addresses for the Xbox's memory.
- Logs: `sdmc:/switch/fable/logs/fable.log`. Saves: `sdmc:/switch/fable/hdd/`.

### Eden (emulator)
Copy the same folder into Eden's SD card (`%APPDATA%\eden\sdmc\switch\fable\`) and open `fable.nro` with Eden
(drag and drop, or `eden.exe <path to fable.nro>`).

## Controls

A/B/X/Y are mapped **by position** by default, so the buttons lie under your thumb where they are on an Xbox
controller. **Switch Settings → Controls → Button Layout** changes it in the game:

| Xbox controller and prompts in the game | Switch, layout **Xbox** (default) | Switch, layout **Nintendo** |
|---|---|---|
| A (bottom) | **B** (bottom) | A |
| B (right) | **A** (right) | B |
| X (left) | **Y** (left) | X |
| Y (top) | **X** (top) | Y |
| Left trigger | L | L |
| Right trigger | R | R |
| White | ZL | ZL |
| Black | ZR | ZR |
| Start | + | + |
| Back | − | − |
| Left / right stick, clicks | Left / right stick, clicks | Left / right stick, clicks |
| D-pad | D-pad | D-pad |

The game's prompts always show the Xbox letters. With **Nintendo** they match the letters on the Switch's buttons: for
"A Select" press the button marked A. With **Xbox** they mean the position: "A" is the bottom button, marked B.

**FPS counter:** hold **+** and **−** together for 3 seconds (player 1) to show or hide the frame rate, the frame time
(ms) and a graph of the last 128 frames at the top of the screen. The line in the graph is 33.3 ms (30 fps); green bars
are up to 37 ms, yellow ones up to 52 ms, red ones longer. Default: off. The game also sees + and − pressed, so it may pause. Not saved; `fps_counter =
true` in the settings file starts with it on.

## Settings

### Switch Settings (in the game)

**Switch Settings** is an entry of the title menu and of the pause menu, below Audio Options. Left and right change a
value. As on the game's own pages, **A** (Accept Changes) keeps what you changed and **B** (Back) undoes the change of
the selected row. The values are saved in `fable-settings.toml`, never in the game's own profile or saves. Rows marked
`*` apply after a restart, all others immediately.

| Title menu | Display |
|---|---|
| ![Title menu with the Switch Settings entry](images/menu-title.jpg) | ![Display page: Aspect Ratio and Frame Generation](images/settings-display.jpg) |
| **Performance** | **Controls** |
| ![Performance page: resolution, framerate, GPU Boost and the speed options](images/settings-performance.jpg) | ![Controls page: button layout](images/settings-controls.jpg) |

#### Display

| Setting | Values (default) | What it does | Good to know |
|---|---|---|---|
| **Aspect Ratio** | Stretched, 4:3 (**Stretched**) | **Stretched** draws the picture over the whole screen. **4:3** shows it in the shape the Xbox made it, with black bars at the sides | The game's picture is always 4:3, so Stretched makes everything a third wider. No effect on speed is expected |
| **Frame Generation** | OFF, ON (**OFF**) | Makes a picture between every two of the game's: 30 fps are shown as 60. The game itself runs at 30 fps while it is on, whatever Framerate says | Needs your own `Lossless.dll` on the SD card ([Installing](#installing)); without it nothing changes. The shaders are made once, in about 10 s, while the game runs. Costs about 4.5 ms of GPU time a picture in handheld mode (GPU Boost on) and some input delay. Fast camera turns can look slightly smeared |

#### Performance

| Setting | Values (default) | What it does | Good to know |
|---|---|---|---|
| **Resolution** | 1x (480p), 1.5x (720p), 2x (960p) (**2x**) | The size the game is drawn at, before it is scaled to the screen. **1x** is the Xbox's 640x480, **1.5x** is 1280x720, **2x** is 1280x960 | The same docked and handheld. **1.5x** has exactly the pixels of the handheld's screen and takes the GPU about a fifth less time than 2x (with Aspect Ratio 4:3 it is 960x720). Pick 1x if the GPU is too slow; the picture gets softer |
| **Framerate** | 30 FPS, 60 FPS (**30 FPS**) | The highest frame rate: **30 FPS** as on the Xbox, or up to **60 FPS** | The game runs at the same speed with both. 60 is a limit, not a promise: busy places such as Oakvale reach 42 to 48 fps |
| **GPU Boost** | OFF, ON (**ON**) | Runs the GPU at 460 MHz in handheld mode instead of the usual 307 MHz. See below | Uses more battery and gets warmer. No effect docked |
| **Fast Vertex Copy** | OFF, ON (**ON**) | Copies each draw's vertices at once, so the game does not wait for the render thread | Part of the step from 6 to 30 fps in Oakvale. OFF is for finding errors |
| **Reuse Constants** | OFF, ON (**ON**) | Shader constants equal to the previous draw's are not uploaded again | OFF if colours or positions look wrong |
| **Geometry Cache \*** | OFF, ON (**ON**) | Unchanged models are drawn from a GPU copy instead of being uploaded every frame | Uses 64 MB of memory. Every reuse is checked byte for byte. Needs a restart |
| **State Tracking \*** | OFF, ON (**ON**) | Only render states the game changed go to the render thread | Needs a restart |
| **Partial Constants \*** | OFF, ON (**ON**) | Only changed vertex shader constants go to the GPU | Needs a restart |
| **Reset to Default** / **Reset Performance** | | Sets this page back to the defaults | Leaves Display and Controls as they are. Rows marked `*` need a restart here too |

**What GPU Boost is:** in handheld mode the Switch normally runs its graphics chip at 307 MHz. 460 MHz is the highest
handheld clock Nintendo itself lets games use, so this is not overclocking beyond the official rates. GPU Boost asks for
that clock while the game runs; closing the game gives the console its own clock back. In Oakvale at 2x a frame takes the
GPU 22.5 ms instead of 32.8 ms, which is 42 fps instead of 29. At 1x the CPU is the limit, so you can turn it
off there to save battery. Docked, the system's clock is higher already and stays as it is. With sys-clk or Horizon OC,
turn it off so that the two do not work against each other.

#### Controls

| Setting | Values (default) | What it does | Good to know |
|---|---|---|---|
| **Button Layout** | Xbox, Nintendo (**Xbox**) | **Xbox:** A/B/X/Y lie where they are on an Xbox controller. **Nintendo:** A/B and X/Y are swapped, so each button does what the letter printed on it says | Applies at once, for all controllers. Only these four buttons change |

### Settings file

`fable-settings.toml` next to the NRO holds everything above and some more. Changes there apply at the next start.
Saving in the game writes the file anew: the values stay, comments are lost.

| Key | Default | What it does | Good to know |
|---|---|---|---|
| `render_scale` | `2` | Resolution: `1` 480p, `1.5` 720p, `2` 960p | In the game. Replaces `render_percent`, which is ignored |
| `aspect_ratio` | `"stretched"` | Aspect Ratio: `"stretched"` or `"4:3"` | In the game |
| `draw_copy`, `reuse_constants`, `geometry_cache`, `state_tracking`, `vertex_constant_push` | `true` | Fast Vertex Copy, Reuse Constants, Geometry Cache, State Tracking, Partial Constants | In the game |
| `buttons_by_name` | `false` | Button Layout: `false` Xbox, `true` Nintendo | In the game |
| `fps_cap` | `30` | Frame rate limit, `0` for none | Framerate in the game (30 or 60). The game's speed stays the same |
| `gpu_boost` | `true` | GPU Boost: 460 MHz in handheld mode | In the game. A `gpu_mhz` other than `0` goes before it |
| `hw_compression` | `true` | Render targets in the GPU's compressed layout | `false` if surfaces show wrong blocks |
| `zcull` | `true` | The GPU skips hidden pixels earlier | `false` if things flicker or are missing |
| `static_vertices` | `true` | Vertices that do not change are copied once | `false` if a model shows an old shape |
| `vsync` | `true` | No tearing | |
| `xbox_720p` | `true` | Tells the game the TV is a 720p HDTV | |
| `anisotropic_filtering` | `0` | `0` as the game asks; `2`, `4`, `8`, `16` sharpen slanted surfaces | Costs GPU time |
| `texture_check_frames` | `1` | Every how many frames textures are checked for changes (1 to 60) | Higher is faster, but textures may update late |
| `deko3d_cached_upload` | `false` | Draw data goes through CPU cached memory | Not verified with Fable; may flicker |
| `render_spin_us` | `0` | Microseconds the render thread waits awake (up to 2000) | Experimental |
| `cpu_mhz` | `1785` | CPU clock while the game runs, restored on exit; `0` leaves the system's | Set `0` with sys-clk or Horizon OC. More heat and battery use than stock |
| `gpu_mhz`, `mem_mhz` | `0` | The same for GPU and memory | `0` leaves the GPU to GPU Boost |
| `saltynx` | `true` | FPS and resolution for Status Monitor, follows ReverseNX-RT | Does nothing without SaltyNX |
| `frame_generation` | `false` | Frame Generation | In the game. Needs `Lossless.dll` |
| `fps_counter` | `false` | FPS counter and frame graph on from the start | |
| `profile` | `false` | Writes `logs/prof.bin` for developers | Does not work in emulators |

## Debugging
- `logs/fable.log`:
  - every 10 s, `perf:` lines (fps, render thread phases, upload split, geometry cache)
  - CPU core placement (`cores: …`)
  - guest traps (`indirect call to … has no recompiled function`: add the address as `[[function]]` in
    `config/game.toml`)
- **Hang watchdog:** if no frame is presented for 8 s and again at 20 s, every guest thread's registers and the code
  addresses on its stack are logged.

## Repository layout

| Path | What |
|---|---|
| `switch/` | The Switch host: startup and settings (`main.cpp`), deko3d renderer (`deko.cpp`, `dk_core.*`, `dk_glsl.*`, `vk_shader.*`), audio, input, clocks, core placement, profiler, overlays |
| `sdk/` | The recompilation SDK: recompiler, XDK signatures (`xdk/5849`), runtime (kernel, D3D8, DirectSound, render thread) |
| `game/` | `config/game.toml` (recompiler input with the hand-made entries), `src/` (game info, hooks, the Switch Settings pages: `menu.cpp`, `menu_defs.cpp`) |
| `tools/` | Build scripts |
| `third_party/` | Zydis, toml++, glslang, SPIRV-Cross, uam, lsfg-deko3d, Dear ImGui, SDL3, Vulkan headers |
| `GRAPHICSMODS.md` | All graphics and performance changes |

## Credits
- **[XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp)** (recompiler and runtime): TGP482.
- **[mvp-nx](https://github.com/xsaja/mvp-nx)** (the Switch layer and deko3d renderer this port starts from): xsaja.
  It credits ChanseyIsTheBest, maddog847, gerisson1996 (BLACK-NX-PORT), RanggaCasper, StevensND, R-drg and others.
- **Frame generation:** the library in `third_party/lsfg-deko3d` (PalindromicBreadLoaf, Dolphin-NX) and its GPU side, from
  [NetherSX2_nx](https://github.com/NaGaa95/NetherSX2_nx), GPL-3.0-or-later. The shaders are Lossless Scaling's and come
  from the player's own `Lossless.dll`.
- **[deko3d](https://github.com/devkitPro/deko3d)** and **[uam](https://github.com/devkitPro/uam)**: fincs.
  **[libnx](https://github.com/switchbrew/libnx)** and **[devkitPro](https://devkitpro.org)**.
- glslang, SPIRV-Cross (Khronos Group), Zydis, toml++, Dear ImGui, SDL, zstd, expat, zlib.

## License
The code in this repository is released under the **GPL-3.0** ([LICENSE](LICENSE)), as mvp-nx, which it is based on.
Third-party parts keep their own licenses ([THIRD_PARTY.txt](THIRD_PARTY.txt)).

<sub>Fable: The Lost Chapters is © Microsoft Corporation / Lionhead Studios. This is an unofficial fan project, not
affiliated with Microsoft, Lionhead or Nintendo. The NRO contains code translated from the game's executable but no
game data. You need your own legally obtained copy.</sub>

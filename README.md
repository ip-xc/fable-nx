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
| Loading a save, Oakvale | ✅ |
| Pause menu, the game's own Options | ✅ |
| **Switch Settings** in the title menu and the pause menu | ✅ (Display, Performance, Controls) |
| Performance | 30 fps in Oakvale in Eden, the cap of the Xbox original. See [GRAPHICSMODS.md](GRAPHICSMODS.md) |
| Other regions, fights, the whole story | Not tested yet |
| Xbox Live | ❌ (network is stubbed: link down) |
| Tested on | Eden emulator, with extracted game files. Not yet run on real hardware |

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

**DirectSound** is mixed in software (Xbox ADPCM, streams, mix bins) and played through libnx's audio renderer.
Bink videos and the WMA decoder run as recompiled game code.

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
- **Internal resolution** of 640x480 (Native) or 1280x960 (2x).

All of these but the first two can be switched in the game: [Switch Settings](#switch-settings-in-the-game).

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
- An `.iso` of the disc in `game/` is meant to work as well, but is not tested with Fable yet. FAT32 cards hold files up
  to 4 GB only.
- Start it in **title mode**: hold **R** while starting any installed game, then pick Fable in the homebrew menu.
  Applet mode (album) does not have enough memory.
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

**FPS counter:** hold **+** and **−** together for 3 seconds (player 1) to show or hide the frame rate and frame time
(ms) at the top right. Default: off. The game also sees + and − pressed, so it may pause. Not saved; `fps_counter =
true` in the settings file starts with it on.

## Settings

### Switch Settings (in the game)

**Switch Settings** is an entry of the title menu and of the pause menu, below Audio Options. Left and right change a
value. As on the game's own pages, **A** (Accept Changes) keeps what you changed and **B** (Back) undoes the change of
the selected row. The values are saved in `fable-settings.toml`, never in the game's own profile or saves. Rows marked
`*` apply after a restart, all others immediately.

#### Display

| Setting | Values (default) | What it does | Good to know |
|---|---|---|---|
| **Aspect Ratio** | Stretched, 4:3 (**Stretched**) | **Stretched** draws the picture over the whole screen. **4:3** shows it in the shape the Xbox made it, with black bars at the sides | The game's picture is always 4:3, so Stretched makes everything a third wider. No effect on speed is expected |

#### Performance

| Setting | Values (default) | What it does | Good to know |
|---|---|---|---|
| **Resolution** | Native, 2x (**2x**) | The size the game is drawn at, before it is scaled to the screen. **Native** is the Xbox's 640x480, **2x** is 1280x960 | The same docked and handheld. Pick Native if the GPU is too slow; the picture gets softer |
| **Fast Vertex Copy** | OFF, ON (**ON**) | Copies each draw's vertices at once, so the game does not wait for the render thread | Part of the step from 6 to 30 fps in Oakvale. OFF is for finding errors |
| **Reuse Constants** | OFF, ON (**ON**) | Shader constants equal to the previous draw's are not uploaded again | OFF if colours or positions look wrong |
| **Geometry Cache \*** | OFF, ON (**ON**) | Unchanged models are drawn from a GPU copy instead of being uploaded every frame | Uses 64 MB of memory. Every reuse is checked byte for byte. Needs a restart |
| **State Tracking \*** | OFF, ON (**ON**) | Only render states the game changed go to the render thread | Needs a restart |
| **Partial Constants \*** | OFF, ON (**ON**) | Only changed vertex shader constants go to the GPU | Needs a restart |
| **Reset to Default** / **Reset Performance** | | Sets this page back to the defaults | Leaves Display and Controls as they are. Rows marked `*` need a restart here too |

#### Controls

| Setting | Values (default) | What it does | Good to know |
|---|---|---|---|
| **Button Layout** | Xbox, Nintendo (**Xbox**) | **Xbox:** A/B/X/Y lie where they are on an Xbox controller. **Nintendo:** A/B and X/Y are swapped, so each button does what the letter printed on it says | Applies at once, for all controllers. Only these four buttons change |

### Settings file

`fable-settings.toml` next to the NRO holds everything above and some more. Changes there apply at the next start.
Saving in the game writes the file anew: the values stay, comments are lost.

| Key | Default | What it does | Good to know |
|---|---|---|---|
| `render_scale` | `2` | Resolution: `1` Native, `2` 2x | In the game. Replaces `render_percent`, which is ignored |
| `aspect_ratio` | `"stretched"` | Aspect Ratio: `"stretched"` or `"4:3"` | In the game |
| `draw_copy`, `reuse_constants`, `geometry_cache`, `state_tracking`, `vertex_constant_push` | `true` | Fast Vertex Copy, Reuse Constants, Geometry Cache, State Tracking, Partial Constants | In the game |
| `buttons_by_name` | `false` | Button Layout: `false` Xbox, `true` Nintendo | In the game |
| `fps_cap` | `30` | Frame rate limit, `0` for none | The original runs at 30 at most; whether the game's speed follows the frame rate is not known |
| `vsync` | `true` | No tearing | |
| `xbox_720p` | `true` | Tells the game the TV is a 720p HDTV | |
| `anisotropic_filtering` | `0` | `0` as the game asks; `2`, `4`, `8`, `16` sharpen slanted surfaces | Costs GPU time |
| `texture_check_frames` | `1` | Every how many frames textures are checked for changes (1 to 60) | Higher is faster, but textures may update late |
| `deko3d_cached_upload` | `false` | Draw data goes through CPU cached memory | Not verified with Fable; may flicker |
| `render_spin_us` | `0` | Microseconds the render thread waits awake (up to 2000) | Experimental |
| `cpu_mhz` | `1785` | CPU clock while the game runs, restored on exit; `0` leaves the system's | Set `0` with sys-clk or Horizon OC. More heat and battery use than stock |
| `gpu_mhz`, `mem_mhz` | `0` | The same for GPU and memory | |
| `saltynx` | `true` | FPS and resolution for Status Monitor, follows ReverseNX-RT | Does nothing without SaltyNX |
| `fps_counter` | `false` | FPS counter on from the start | |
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
| `third_party/` | Zydis, toml++, glslang, SPIRV-Cross, uam, Dear ImGui, SDL3, Vulkan headers |
| `GRAPHICSMODS.md` | All graphics and performance changes |

## Credits
- **[XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp)** (recompiler and runtime): TGP482.
- **[mvp-nx](https://github.com/xsaja/mvp-nx)** (the Switch layer and deko3d renderer this port starts from): xsaja.
  It credits ChanseyIsTheBest, maddog847, gerisson1996 (BLACK-NX-PORT), RanggaCasper, StevensND, R-drg and others.
- **[deko3d](https://github.com/devkitPro/deko3d)** and **[uam](https://github.com/devkitPro/uam)**: fincs.
  **[libnx](https://github.com/switchbrew/libnx)** and **[devkitPro](https://devkitpro.org)**.
- glslang, SPIRV-Cross (Khronos Group), Zydis, toml++, Dear ImGui, SDL, zstd, expat, zlib.

## License
The code in this repository is released under the **GPL-3.0** ([LICENSE](LICENSE)), as mvp-nx, which it is based on.
Third-party parts keep their own licenses ([THIRD_PARTY.txt](THIRD_PARTY.txt)).

<sub>Fable: The Lost Chapters is © Microsoft Corporation / Lionhead Studios. This is an unofficial fan project, not
affiliated with Microsoft, Lionhead or Nintendo. The NRO contains code translated from the game's executable but no
game data. You need your own legally obtained copy.</sub>

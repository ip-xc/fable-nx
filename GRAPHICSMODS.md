# GRAPHICSMODS – graphics and performance changes

Every change this port makes to rendering and performance, why it was made, what it costs, and how to switch it
off. Comments in the code point here.

Target: **Nintendo Switch V1 (Tegra X1, Erista) in handheld mode**: 3 usable CPU cores (Cortex-A57), Maxwell GPU
with 256 CUDA cores at 307–460 MHz, 4 GB LPDDR4 shared between CPU and GPU, 1280×720 screen.

Test setup: the Eden emulator (handheld, CPU accuracy "Accurate") and a Switch in handheld mode. Eden makes CPU writes to GPU-visible memory
much more expensive than real hardware does, so absolute numbers differ on a console. The changes cut work that
costs time on both.

## Measurements (Oakvale)

**On a Switch** (handheld, CPU 1785 MHz, GPU Boost), standing in front of the tavern, about 1,240 draws, 25.12.2026:

| Resolution | Limit | fps | Median / 99 % of frame times | GPU | Render thread | Title thread, recording |
|---|---|---|---|---|---|---|
| Native | 30 | 30.0 | 29 to 33 / 45 ms | 6.5 ms | 19 ms | 6.4 ms |
| Native | 60 | 34.4 to 35.2 | 26 / 37 ms | 6.5 ms | 19 ms | 6.2 ms |
| 2x | 30 | 29.9 to 30.0 | 29 to 35 / 45 ms | 23.5 ms | 20 ms | 6.6 ms |
| 2x | 60 | 31.8 to 33.3 | 28 / 40 ms | 23.5 ms | 20 ms | 6.6 ms |
| 2x, GPU Boost off | 60 | 27.4 to 27.5 | 36 / 38 ms | 34.5 ms | 36 ms (waits for the GPU) | 6.3 ms |

Before sections 9 to 13: 30 fps at Native (GPU 12.5 ms) and 19.5 to 19.8 fps at 2x (GPU 49 ms). Without a lock the title
thread is the limit now (about 29 ms a frame, spread over thousands of small game functions).

**In Eden:** With the options of this document on, Oakvale runs at 30 fps, the cap; without them it ran at 6. The geometry cache
saves about 6 MB of uploads per frame there (1,400 hits). Other places are not measured yet.

The `perf:` lines in `logs/fable.log` (every 10 s) report the values: fps, ms per frame by phase, upload split,
geometry cache hits, vertex constant pushes.

---

## 1. Write combined pointers (correctness and CPU)
**Problem:** D3D's `Lock2DSurface` hands out pointers in the Xbox's write combined view of physical memory
(`| 0xF0000000`). Horizon maps physical memory only once, so that view does not exist on the Switch.
Writes landed nowhere: empty loading screens and missing textures.

**First fix (removed again):** folding every memory access of the recompiled code from `0xF…` to `0x8…`. It worked,
but cost a compare on every load and store and made the NRO much larger.

**Current fix:** a `[[hook]]` right after each of the two instructions in the XBE that make such a pointer
(`[[hook]]` in `config/game.toml`, `game/src/game/hooks.cpp`) folds those pointers alone. Host code reads
guest memory through `Fold()` (`sdk/runtime/kernel/kernel.h`), which costs one compare in a few host helpers.
- Fallback: building with `-DPORT_FOLD_WC_ALL` restores the fold on every access (`sdk/runtime/cpu/x86_ops.h`).

## 2. Geometry cache (render thread upload)
**Problem:** every draw's vertex and index data was copied into the GPU upload ring every frame,
although most of the level geometry never changes.

**Change** (`switch/deko.cpp` `GeoLookup`):
- **Copy:** data of 512 bytes or more that is seen with the same bytes in a later frame gets a copy in a 64 MB GPU
  block. Data that changes every frame is never copied.
- **Lookup:** a key is made from the length and 8 samples. A hit is confirmed by **comparing every byte** against a
  CPU shadow copy, so a hit is always exact. The comparison reads plain heap memory; comparing against the GPU-mapped
  copy was 10× slower.
- **Full cache:** the GPU finishes its work (`Submit(true)`) and the cache starts over. This runs before anything of
  the current draw is reserved in the ring, so the ring stays consistent.
- **GPU coherence:** handled as for the upload ring (CPU cache flushed after writing, reuse only after a submission
  boundary).
- **Result:** about 6 MB per frame not uploaded in Oakvale.
- **Off:** `geometry_cache = false`.

## 3. Vertex shader constants by command (render thread)
**Problem:** when any of the 192 vertex constants changed, all 3 KB went into the upload ring again (and were compared
in full first).

**Change:**
- **Render thread:** it now counts the changes it applies to `State::vsc` (`gpu::g_vsc_gen`) and records the touched
  byte range (`g_vsc_dirty_lo/hi`), in `sdk/runtime/gpu/render_thread.cpp`. Changes only ever arrive as deltas of
  bytes that differ, so the counter is exact.
- **deko3d:** it keeps **one** vertex constant buffer and updates just the changed registers with
  `dkCmdBufPushConstants`. That is Maxwell's in-order constant buffer update (`LoadConstbufData`), so earlier draws
  keep the values they had.
- **Fallback:** without a render thread the counter stays 0 and the old path (compare, upload) is used.

## 4. Draw constants by draw kind
- The fixed function block of `DrawConstants` (`wv` to `lt`, about 1.4 KB) is read only by the fixed function vertex
  shader of a transformed draw (`gpu/shaders.cpp` `FixedVertexHlsl`). Other draws compare and upload the 704 bytes
  before it. **Not used with Fable yet:** the whole block is still uploaded until the split is verified.
- Fixed function draws and the others each keep their own "last upload". Otherwise the alternating sizes would stop
  every reuse.

## 5. Sampler descriptors
- **Bug fixed:** `DkSampler` has padding after `compareEnable` that nothing initialises. Hashing the struct as it was
  gave the same sampler new descriptor slots again and again. The key is now built from the fields alone (`SamplerSlot`).
- The pool went from 1,024 to 4,096, the Maxwell maximum (`switch/dk_core.h`). When it is full, slots from 2 on are
  reused instead of failing ("out of sampler descriptors").

## 6. CPU cores (the biggest lever on a console)
**Problem:** Horizon keeps a thread on the core it was created on, unless its affinity mask allows others. libnx
creates every thread (pthread, std::thread, `threadCreate(-2)`) on the process's default core with that core alone in
the mask. Game logic, render thread, audio and loading threads therefore all shared core 0.

**Change** (`switch/profiler.cpp` `port_place_thread`, called from each thread):

| Thread | Ideal core | Mask |
|---|---|---|
| Game (guest) threads | 0 | 0–2 (the kernel moves them to an idle core) |
| Render thread | 1 | 1 only |
| DSound mixer, audio output, vertical blank, deko3d shader compiler | 2 | 0–2 |

Core 3 belongs to the system and is never used. The log lists every placement (`cores: …`).

## 7. CPU boost clock
`cpu_mhz = 1785` is now the default: the console's own boost clock (official maximum, also used by the system for
loading). The game logic and the render thread are CPU bound. The console's clock is restored on exit.
`cpu_mhz = 0` keeps the system's (needed with sys-clk or Horizon OC). For the GPU see section 11.

## 8. Shader compilation off the game's core
The deko3d shader compiler (uam) runs on core 2. On first appearance a new effect still stutters once while its
shader compiles; afterwards it is in `shadercache/`.

## 9. Alpha test in the shader key (GPU)
Every pixel shader ended in an alpha test with `discard`, its function read from the constants. A shader with `discard`
stops the GPU from rejecting hidden pixels before it shades them. The test's function is now part of the shader's key
(`PixelKey::alpha_func`): no test, no `discard`. GPU time at 2x: 44.9 to about 38.5 ms (307 MHz). The shaders are built
anew once after the update.

## 10. Compressed render targets (GPU)
Render targets are created with `DkImageFlags_HwCompression`, which saves memory bandwidth. At 2x: about 38.5 to 34.6 ms.
**Off:** `hw_compression = false`.

## 11. GPU Boost
`gpu_boost` (Switch Settings) sets the GPU to 460.8 MHz in handheld mode, the highest rate the system gives titles there,
instead of 307.2 (`switch/clocks.cpp`). At 2x: 34.5 to 23.5 ms. Docked nothing is asked for. The console's clock is
restored on exit. Memory at 1600 MHz in handheld mode gave about 2 fps more, but is above the system's handheld rate and is not
used.

## 12. Vertices of odd sizes (render thread)
Elements of 4 bytes in vertices whose size is not a multiple of 4 (14 bytes in Fable, 279 draws a frame in Oakvale) were
converted to floats one by one. They are now copied to a stride of 16 and read by the GPU as they are
(`gpu/vertex.cpp`). Assembly: 6.5 to 3.3 ms a frame.

## 13. Hot functions together (title thread)
2,500 of the 74,507 recompiled functions make up more than 99 % of the time in the profiles, but lay scattered over 35 MB.
`game/src/game/hot_functions.h` declares them `hot`, so the linker puts them side by side: fewer misses in the
instruction cache and the TLB. The list holds function addresses only.

## 14. Game time above 30 fps
Fable predicts when a frame will be seen by counting the frames the GPU has finished, through a callback in the push
buffer (`D3DDevice_InsertCallback`). That callback was never called, so by the code the game's time would have run ahead above
30 fps. It is called now (`game/src/game/timing.cpp`). Measured at 31 to 45 fps: 10.02 s of game time in 10.02 s.

## 15. Frame Generation (optional)
`frame_generation` (Switch Settings, Display; off by default) shows a generated picture between every two of the game's,
with the shaders of the player's own `Lossless.dll` on deko3d (`switch/framegen.cpp`, `third_party/lsfg-deko3d`). The DLL
and the shaders made from it are not part of this repository. While it is on, the game runs at 30 fps at most.

Measured on a console: handheld, 2x, GPU Boost on, 1280x720, performance mode, flow scale 1/4:

| | Off | On |
|---|---|---|
| Oakvale, village square: game | 28.5 fps | 27.4 fps |
| Oakvale, village square: shown | 28.5 fps | 55 fps |
| Title, movies, quiet places: shown | 30 fps | 60 fps |

- GPU time: 4.2 to 4.8 ms a generated picture. Memory: 12.8 MB of images.
- The 25 shaders are made once (9.3 s, beside the running game) and cached on the SD card.
- On the village square both sides are near the 33.3 ms of a 30 fps frame before frame generation adds anything: GPU 25.3 ms,
  render thread 21.5 ms, title thread without pause (`idle` 0.15 ms). It is the title thread that misses the 30 fps.
- The pause of about 12 s when a game loads is the same with it off (12.8 s) and on (11.8 s).
- Fast camera turns can look slightly smeared. **Not measured:** docked mode, long sessions.

---

## Options in `fable-settings.toml`
`fps_cap`, `frame_generation`, `gpu_boost`, `hw_compression`, `geometry_cache`, `cpu_mhz`, `gpu_mhz`, `mem_mhz`, `render_scale`, `texture_check_frames`, `state_tracking`,
`draw_copy`, `reuse_constants`, `render_spin_us`, `anisotropic_filtering`. See the comments in the file.

## Known limits and next steps
- **Candidates (not done):**
  - pre-record static state as command lists
  - fewer texture content checks for textures that are only sampled
  - fewer copies of vertices that did not change (6.5 % of the title thread)
  - evenly spaced frames with the 30 FPS lock (they alternate between about 28 and 45 ms)
  - ZCULL (off, not tested)
- **Not measured:** docked mode, other regions, fights.

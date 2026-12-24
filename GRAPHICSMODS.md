# GRAPHICSMODS – graphics and performance changes

Every change this port makes to rendering and performance, why it was made, what it costs, and how to switch it
off. Comments in the code point here.

Target: **Nintendo Switch V1 (Tegra X1, Erista) in handheld mode**: 3 usable CPU cores (Cortex-A57), Maxwell GPU
with 256 CUDA cores at 307–460 MHz, 4 GB LPDDR4 shared between CPU and GPU, 1280×720 screen.

Test setup so far: the Eden emulator (handheld, CPU accuracy "Accurate"). Eden makes CPU writes to GPU-visible memory
much more expensive than real hardware does, so absolute numbers differ on a console. The changes cut work that
costs time on both.

## Measurements (Oakvale, in Eden)

With the options of this document on, Oakvale runs at 30 fps, the cap; without them it ran at 6. The geometry cache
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
`cpu_mhz = 0` keeps the system's (needed with sys-clk or Horizon OC). The GPU clock stays the system's.

## 8. Shader compilation off the game's core
The deko3d shader compiler (uam) runs on core 2. On first appearance a new effect still stutters once while its
shader compiles; afterwards it is in `shadercache/`.

---

## Options in `fable-settings.toml`
`geometry_cache`, `cpu_mhz`, `gpu_mhz`, `mem_mhz`, `render_scale`, `texture_check_frames`, `state_tracking`,
`draw_copy`, `reuse_constants`, `render_spin_us`, `anisotropic_filtering`. See the comments in the file.

## Known limits and next steps
- **Game speed:** whether it follows the frame rate is not known. The cap is 30 fps, as on the Xbox.
- **Candidates (not done):**
  - pre-record static state as command lists
  - fewer texture content checks for textures that are only sampled
  - GPU timestamps on hardware to see whether the GPU is a limit at 460 MHz handheld
- **Real hardware:** all numbers so far come from Eden. On a V1 the upload part is cheaper and the CPU part may be
  slower. Measure there with the `perf:` lines.

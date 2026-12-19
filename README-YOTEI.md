# KytyPS5 — Ghost of Yōtei Fork (`v0.2.1`)

A focused open-source fork tuned and measured for **Ghost of Yōtei (PS5, `PPSA26344`, version `02.002.000`)**.

- **Repository & Downloads:** [damalama487-ops/KytyPS5-Yotei](https://github.com/damalama487-ops/KytyPS5-Yotei) ([Releases](https://github.com/damalama487-ops/KytyPS5-Yotei/releases))
- **License:** **GPL-2.0** (see [`LICENSE`](LICENSE) and [`LICENSES/`](LICENSES/) for third-party notices including Qt LGPL-3.0, MIT, GPL-3.0, and OFL-1.1 fonts).
- **Authorship chain:** [Kyty](https://github.com/InoriRus/Kyty) by InoriRus → [KytyPS5](https://github.com/KytyPS5/KytyPS5) → [KytyPS5-Erlou](https://github.com/Erlou93/KytyPS5-Erlou) by Erlou93 → **KytyPS5-Yotei** fork by **damaLama487**.

> **Important:** This repository and its release packages contain **no game files, no firmware, no saves, no copyrighted assets, and no precompiled game pipeline binaries (`PPSA26344.bin`)**. You must supply your own legally obtained dump of the game.

---

## Quick Start

1. **Choose the right release archive:**
   - **`KytyPS5-Yotei-v0.2.1-win64-x86-64-v3.zip`** — **Recommended for most users** (universal AVX2 / `x86-64-v3` build with PGO + ThinLTO for Intel Core and AMD Ryzen 1000–7000 CPUs).
   - **`KytyPS5-Yotei-v0.2.1-win64-znver5.zip`** — **AMD Ryzen 9000 series only** (`znver5` + PGO + ThinLTO). Do not run this archive on older CPUs.
2. Unpack into a writable folder (not `Program Files`). The emulator stores saves, logs, and shader caches next to itself; settings live in `Kyty.ini`.
3. Launch **`launcher.exe`**, select your Ghost of Yōtei `02.002.000` game folder (containing `eboot.bin` and `sce_sys`).
4. Go to **Shaders → Import hints…** and pick `hints\PPSA26344_02.002.000.kyhints`, then click **Precompile shaders**.
5. Once precompilation completes, return to **Play** and start the game.
   - In-game performance panel: `F2` toggles the overlay, `Shift+F2` toggles details.
   - Controller vibration (`0–100%`), speaker volume (`0–100%`), lightbar color, and button/key mappings (including `GyroHoldModifier` and `TouchPadSwipeModifier`) are all on the **Controls** page of the left sidebar.

---

## What's New in This Fork (`v0.2.1` vs Erlou93 `v0.1.6`)

### Performance & Rendering
- **ReBAR Readback (`KYTY_BAR_READS=1`, `KYTY_PERF_BAR_LIMIT_KIB=1024`)**: Configurable `BufferCache::BarMaxBytes()` (default `1024 KiB`, clamped `[4, 4096] KiB`). Serves `99.79%` of `ReadMemory_Sync` reads directly through BAR on supported GPUs, delivering **+6.80% FPS in Village, +9.94% in Gate, +8.13% in Field, and +3.57% in NewGameCutscene** with far fewer frame hitches.
- **Direct Subword Stores (`KYTY_PERF_DIRECT_SUBWORD_STORE=1`)**: Replaces `OpAtomicAnd + OpAtomicOr` pairs with direct 8/16-bit `OpStore` over `PhysicalStorageBuffer` (`StorageBuffer8BitAccess`/`16BitAccess`). Verified with `spirv-val` (`14/14 PASS`) and Twin (`differ=0` across `1.59B` words).
- **Zero-Staging Depth Copies (`KYTY_PERF_ZERO_STAGING_DEPTH=1`)**: Replaces 20 per-frame staging-buffer depth/R32 copies with single-pass GPU shaders (`gpu_depth_to_r32.comp`, `gpu_r32_to_depth.frag`), cutting depth conversion cost from `0.94–0.95 ms` to `0.075–0.082 ms/frame` with `0` Vulkan validation errors.
- **Event-Driven Immediate Flip & VRR (`KYTY_PERF_VRR_IMMEDIATE_FLIP=1`)**: Preserves guest 60 Hz pacing while slashing `FlipPublish → Present` latency from `8.707 ms` to `0.367 ms` (`0.072 ms` in mode `2`) and cutting `step50` stalls in Gate (`45.0% → 17.6%`).
- **SPIR-V IR Optimizations & Disk Cache**:
  - `KYTY_PERF_AC_META_HOIST=1` — hoists repeated `OpAccessChain + OpArrayLength` buffer metadata without register pressure growth.
  - `KYTY_PERF_BUFFER_ADDR_REUSE=1` — reuses validated `BufferByteAddress` bounds checks (`Twin 1024/1024 differ=0`).
  - `KYTY_PERF_SPIRV_OPT` + `KYTY_PERF_SPIRV_OPT_DISK_CACHE=1` — caches `spirv-opt` output for 8 heavy compute shaders under `_PipelineCache/spirv_opt_cache/` so subsequent launches run `0` optimizer passes (`opt_ms=0.0`).
  - Per-hash Wave64 tuning (`KYTY_PERF_WAVE64_FORCE_PAIR`, `KYTY_PERF_WAVE64_FORCE_LANES`) verified by Twin and visual diff.
- **BDA MapTime Batching (`KYTY_BDA_MAPTIME_SPAN=128`, `KYTY_BDA_MAPTIME_UPFRONT=0`)**: Larger 256 MiB import spans reduce `bda_import_ms` from `4206–5509 ms` (23–29 granules) to `2345–2815 ms` (11–12 granules). Upfront import stays off to avoid `ErrorDeviceLost`.
- **Clean Defaults**: `KYTY_DIAG_OCCLUSION_DUMP=0`, `KYTY_GPU_THREAD_CPUS=off`, `shader_validation_enabled=false`.
- **PGO + ThinLTO Build Pipeline (`clang-cl 20.1.8`)**: Trained across Village, Gate, and Field (`15,356` functions, `297B` counters) with `-flto=thin` and `/opt:lldltojobs=8`, available in both universal `x86-64-v3` and `znver5` builds.

### Compatibility & Visual Fixes (Inherited & Preserved)
- **`.kyhints` / `.journal` Binary Compatibility**: Restored `StageRuntimeV016Bytes` layout fingerprint (`SchemaFingerprint = 0xa20a9624afa530f1`, `GraphicsSchemaFingerprint = 0xffb5314171cdb67e`) so `11,969 / 11,969` shipped v0.1.6 hints import cleanly with `0` mismatches.
- **Missing Faces Fix (`readback_linear_images = true`)**: Preserved on by default (fixes invisible character faces).
- **Tessellation & Helper Lanes**: `tessellation_enabled = true` by default; `EXEC` helper-lane preservation from `v0.1.6` intact for sharp distant terrain and mip selection.
- *(Transparency note: no separate custom head-geometry patch exists in this fork beyond the inherited `v0.1.6` missing-faces readback and tessellation support.)*

### Controls & Launcher Redesign (`v0.2.1`)
- **Rebranded for this fork**: `v0.2.1`, `by damaLama487`, repository and update-feed URLs pointed at `damalama487-ops/KytyPS5-Yotei`, full GPL-2.0 attribution in About.
- **Single-Game Streamlined Play Page**: Removed the old 7-icon toolbar and search bar; removed user-facing entries to the legacy OS-palette `Global settings`, `Edit game settings`, and popup `InputMappingDialog` dialogs.
- **New Styled `Controls` Page** in the unified left sidebar:
  - **Vibration intensity** slider (`0–100%`, step 5%, live `%` readout) — controls both DualSense and Xbox/SDL rumble via `controller_vibration_intensity`.
  - **Controller speaker volume** slider (`0–100%`, step 5%, live `%` readout).
  - **Lightbar color** (`#RRGGBB`) and **Audio input (microphone)** fields.
  - Embedded styled **Button & Key Bindings** table (high-contrast headers, alternating rows, `Custom keyboard…` / `Custom gamepad…` / `Clear` / `Reset defaults`), preserving **GyroHoldModifier**, **TouchPadSwipeModifier**, mouse sensitivity, Xbox rumble threshold, `Kyty.ini` format, and CLI `--export-input-mapping`.
- **Expanded `Display` Page**: Added `Enable HDR10 output`, `Auto-hide cursor`, and `Skip startup notice screens` toggles alongside resolution (`Auto`), fullscreen, present mode (`Immediate` default), and performance overlay.
- **Updated `yotei_perf_pack` (`v0.2.1`)**: Ships with `KYTY_BAR_READS=1`, `KYTY_PERF_BAR_LIMIT_KIB=1024`, `KYTY_GPU_THREAD_CPUS=off`, `KYTY_BDA_MAPTIME_SPAN=128`, `KYTY_BDA_MAPTIME_UPFRONT=0`, `KYTY_DIAG_OCCLUSION_DUMP=0`, and `KYTY_PERF_SPIRV_OPT_DISK_CACHE=1`.

---

## Performance & Benchmarks

Measured on **AMD Ryzen 7 9800X3D · NVIDIA RTX 4070 Ti SUPER 16 GB (driver 621.24) · 1920×1080 internal render → 2560×1440 output · Vulkan `Immediate` · warmed pipeline cache · `PrivateClean` ABBA (`2+2` runs per scene)**.

### `v0.2.0` (`BAR=0`) vs `v0.2.1` (`s4pgo`, `BAR=1`, `1024 KiB`)

| Scene (`warmup+samples`) | Build | Avg FPS | Median `p50` (ms) | Steady `trimmed_mean` ≤100 ms (ms) | GPU busy (ms) | Hitches ≥80 ms | Hitches ≥120 ms | Hitches ≥250 ms | Max frame time (ms) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Village** (`360+600`) | `v0.2.0` (`BAR=0`) | 20.64 | 47.75 | 48.32 | 38.11 | 1 / 1 | 1 / 1 | 0 / 0 | 121.0 / 146.4 |
| **Village** (`360+600`) | **`v0.2.1`** (`BAR=1`) | **22.04 (+6.80%)** | **44.16 (−3.60)** | **45.37 (−2.95)** | **35.59 (−2.51)** | **0 / 0** | **0 / 0** | 0 / 0 | **68.5 / 66.7** |
| **Gate** (`360+600`) | `v0.2.0` (`BAR=0`) | 25.94 | 38.85 | 38.40 | 31.10 | 1 / 1 | 1 / 1 | 0 / 0 | 121.2 / 143.1 |
| **Gate** (`360+600`) | **`v0.2.1`** (`BAR=1`) | **28.52 (+9.94%)** | **35.89 (−2.96)** | **35.07 (−3.33)** | **28.72 (−2.38)** | **0 / 0** | **0 / 0** | 0 / 0 | **51.3 / 49.3** |
| **Field** (`360+600`) | `v0.2.0` (`BAR=0`) | 25.73 | 38.03 | 38.46 | 30.66 | 3 / 2 | 3 / 1 | 0 / 0 | 143.9 / 150.0 |
| **Field** (`360+600`) | **`v0.2.1`** (`BAR=1`) | **27.83 (+8.13%)** | **36.25 (−1.78)** | **35.74 (−2.72)** | **29.25 (−1.41)** | **1 / 1** | **1 / 1** | 0 / 0 | 136.3 / 178.9 |
| **NewGameCutscene** (`240+960`) | `v0.2.0` (`BAR=0`) | 12.31 | 70.22 | 62.34 | 64.87 | 369 / 370 | 84 / 88 | 17 / 11 | 1784.2 / 1120.6 |
| **NewGameCutscene** (`240+960`) | **`v0.2.1`** (`BAR=1`) | **12.74 (+3.57%)** | **68.08 (−2.14)** | 67.99 (+5.65\*) | **64.54 (−0.33)** | **228 / 296** | **22 / 43** | 4 / 19 | 1166.1 / 1498.2 |

*\*In `NewGameCutscene`, frames that previously spiked past 100 ms moved down into the 80–100 ms range, so they are now included in `trimmed_mean` ≤100 ms; overall `mean_ms` still improved (`81.44 → 78.77 ms`), and ≥80 ms / ≥120 ms hitches dropped sharply.*

### Earlier Reference: `v0.1.6` Stock vs `step1_clean_span128`

- **Village:** `19.80 / 19.64 → 20.78 / 20.68 FPS` (`gpu_busy 39.73–40.50 → 37.64–37.86 ms`), `bda_import_ms 4244–4565 → 2662–2693 ms`.
- **Gate:** `24.97 / 24.67 → 25.86 / 25.96 FPS` (`gpu_busy 32.25–32.40 → 30.45–30.62 ms`), `bda_import_ms 4206–4447 → 2695–2786 ms`.
- **Field:** `24.64 / 24.69 → 24.90 / 25.41 FPS` (`gpu_busy 32.21–32.28 → 30.26–30.33 ms`), `bda_import_ms 5274–5509 → 2345–2408 ms`.

### Column Guide
- **Avg FPS** — average frames per second across the measured window (higher is better).
- **Median `p50`** — typical frame time; half of all frames finish faster than this (lower is better).
- **Steady `trimmed_mean` ≤100 ms** — average frame time ignoring rare >100 ms outliers (shows normal gameplay smoothness).
- **GPU busy** — time the GPU spent actively executing work per frame (lower is better).
- **Hitches ≥80 / ≥120 / ≥250 ms** — number of noticeable slow frames during the run (lower is better; `0` means smooth).
- **Max frame time** — single worst stutter during the run (lower is better).

---

## Shader Precompilation (`.kyhints`)

The release packages include `hints/PPSA26344_02.002.000.kyhints` (SHA-256 `80F130CF2BD94A7E13377376B74D7DC2BD0F118E3F08F843344E370406F7ED26`).

- It contains **zero game code, zero shaders, and zero copyrighted assets** — only file sizes and XXH3 hashes identifying which shaders/pipelines exist in Ghost of Yōtei `02.002.000`.
- During **Import hints + Precompile**, the emulator reads those shaders from **your own legal copy of the game** and compiles a local Vulkan pipeline cache tailored to your GPU and driver.
- All `11,969 / 11,969` hints import cleanly with `0` mismatches.
- After the first precompile, subsequent launches reuse both the pipeline cache and `_PipelineCache/spirv_opt_cache/`.

---

## System Requirements

- Windows 10/11 64-bit
- AVX2-capable CPU (`x86-64-v3` archive) or AMD Ryzen 9000 (`znver5` archive)
- Vulkan 1.3 GPU with up-to-date drivers (measured on RTX 4070 Ti SUPER 16 GB; AMD/Intel are untested)
- 32 GB system RAM recommended

# KytyPS5 Yōtei v0.5.0

This release targets Ghost of Yōtei **02.002.000 (PPSA26344)** on Windows x64. It brings a new English launcher, scene-aware shader preparation, revised frame scheduling and fixes for textures, depth and video memory. The biggest change in the gameplay tests was in Village, where the measured rate rose from 22.04 to 28.41 FPS.

**Choose one ZIP** from [Downloads](https://github.com/damalama487-ops/KytyPS5-Yotei/releases/tag/v0.5.0). Use **AVX2** for most compatible Intel and AMD systems. Use **znver5** only on AMD Zen 5. Both packages contain the same launcher and use PGO and ThinLTO. If you are unsure which to use, choose AVX2. Across these four runs the two builds differed by at most 0.13 FPS on the test PC.

## Performance compared with v0.2.1

**These figures compare two complete play profiles.** The older runs used Stock and Default output without DLSS. The new runs used Stable, Direct1440V2, DLSS Quality and different effect settings. The changes in image quality and workload contribute to the results. A fresh installation uses different settings from this benchmark.

| Scene | 0.2.1 FPS | 0.5.0 AVX2 FPS | Change | 0.5.0 Zen 5 FPS | Change |
| --- | ---: | ---: | ---: | ---: | ---: |
| Gate | 28.52 | 33.63 | +17.9% | 33.54 | +17.6% |
| Village | 22.04 | 28.28 | +28.3% | 28.41 | +28.9% |
| Field | 27.82 | 31.61 | +13.6% | 31.56 | +13.4% |
| Opening | 12.74 | 19.69 | +54.5% | 19.80 | +55.4% |

Tests ran on a Ryzen 7 9800X3D and RTX 4070 Ti SUPER 16 GB with a warm cache, 1920×1080 rendering and 2560×1440 output, Immediate presentation. The new tests used no frame generation or Reflex. They kept Performance Mode 2 in cutscenes, skipped nine surface emitters and reduced the particle cap to one eighth. Lightweight cutscene cloth was off. The effect seed was fixed at 2601 for the new measurements only. Normal play keeps random variation.

Each old result averages two archived runs. Each new column uses one run per scene from the December 31 release candidate, before the final version and launcher rebuild. The emulation code and training profile carry over. Small differences between CPU builds need repeat tests.

### Frame times and long frames

| Scene | Version | Mean | ≤100 | p50 | p95 | p99 | GPU busy | GPU wait | Long frames | Max |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Gate | 0.2.1 | 35.07 | 35.07 | 35.89 | 43.63 | 45.95 | 28.72 | 6.34 | 0/0/0 · 0/0/0 | 51.29 / 49.33 |
| Gate | AVX2 | 29.73 | 29.73 | 29.54 | 33.43 | 36.89 | 25.79 | 3.94 | 0/0/0 | 43.36 |
| Gate | Zen 5 | 29.82 | 29.82 | 29.61 | 32.90 | 38.39 | 25.89 | 3.93 | 0/0/0 | 42.90 |
| Village | 0.2.1 | 45.37 | 45.37 | 44.16 | 58.49 | 61.63 | 35.59 | 9.78 | 0/0/0 · 0/0/0 | 68.51 / 66.70 |
| Village | AVX2 | 35.36 | 35.36 | 34.81 | 40.84 | 47.57 | 32.22 | 3.14 | 0/0/0 | 52.34 |
| Village | Zen 5 | 35.20 | 35.20 | 34.74 | 40.44 | 44.43 | 32.36 | 2.84 | 0/0/0 | 55.19 |
| Field | 0.2.1 | 35.94 | 35.74 | 36.25 | 44.68 | 49.05 | 29.25 | 6.69 | 1/1/0 · 1/1/0 | 136.33 / 178.93 |
| Field | AVX2 | 31.63 | 31.63 | 31.16 | 36.49 | 43.92 | 27.88 | 3.75 | 0/0/0 | 53.54 |
| Field | Zen 5 | 31.69 | 31.69 | 31.33 | 36.34 | 44.74 | 27.67 | 4.02 | 0/0/0 | 48.13 |
| Opening | 0.2.1 | 78.77 | 67.99 | 68.08 | 106.89 | 343.20 | 64.54 | 14.23 | 228/22/4 · 296/43/19 | 1166.06 / 1498.19 |
| Opening | AVX2 | 50.80 | 49.97 | 50.25 | 69.54 | 82.39 | 46.36 | 4.44 | 12/5/1 | 385.80 |
| Opening | Zen 5 | 50.50 | 49.50 | 49.92 | 69.54 | 88.33 | 45.89 | 4.61 | 17/3/1 | 578.42 |

All times are in milliseconds. Each row for v0.2.1 shows the mean of the two runs for timing statistics and both observations for counts and maximum. The three counts give frames lasting at least 80, 120 and 250 ms, respectively. All frames contribute to FPS and percentiles. Only the column marked ≤100 excludes frames over 100 ms.

We used the v0.2.1 PresentMon windows with SyncInterval 0 and tearing allowed. Gameplay skips 360 frames and measures the next 600. The opening skips 240 after the world marker and measures the next 960. FPS is 1000 divided by mean frame time. Percentiles use linear interpolation.

### Opening cinematic over an equal 82 seconds

A fixed frame count covers less of the cinematic at a higher frame rate. This second check uses the same elapsed time from the world marker.

| Build | Frames | FPS | p99 (ms) | ≥100 ms | Max (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0.2.1-r2 | 1137 | 13.86 | 166.95 | 68 | 1166.06 |
| 0.2.1-r3 | 1096 | 13.35 | 177.72 | 78 | 1095.21 |
| 0.5.0 Zen 5 | 1697 | 20.67 | 84.81 | 11 | 578.42 |
| 0.5.0 AVX2 | 1690 | 20.57 | 80.60 | 11 | 385.80 |

Long pauses remain possible. The longest frame in the Zen 5 run took 578 ms. The three measured gameplay windows in both new builds had no frames at or above 80 ms. Loading and the rest of the game fall outside those windows.

[Download the per-run measurements](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.0/docs/performance-v0.5.0.tsv)

## Changes since v0.2.1

### Launcher and game settings

- The English launcher groups settings under **Graphics & Profiles**, **Cutscenes**, **Cloth and hair**, **Fabric properties**, **Particles** and **Debug**. Effect controls explain what changes on screen. Saved selections migrate by setting ID. Switching profiles clears conflicting overrides.
- Choose the internal resolution separately from output and adjust world detail, character detail, lighting, shadow distance and shadow quality. Keep Performance Mode 2 lets the selected gameplay settings continue into cinematics without silently forcing a separate detail preset.
- Cutscene settings let you reduce expensive effects and simulation independently of ordinary gameplay. Lighter cloth changes motion. Fabric options affect stiffness, gravity, drag, flutter and collisions. The particle cap and surface emitters affect density and visible effects. Leave them at their original settings if appearance matters most.
- FSR 3 works without optional NVIDIA libraries. On compatible hardware you can select a folder containing a trusted DLSS runtime. DLSS Super Resolution, frame generation and Reflex have separate requirements. Missing DLSS Super Resolution files trigger the FSR fallback. No NVIDIA DLLs are bundled.
- The rightmost **Debug** tab separates detailed resource, graphics, CPU, frame and shadow logs. These are off by default. Normal logs retain five-second summaries with FPS, average and worst frame times and pauses of 100 ms or more. Video memory alerts remain active. F2 toggles the performance overlay.

### Frame delivery and CPU work

- Graphics work used to run far enough ahead to delay compute work needed by the game. The default queue preset now limits graphics lead to 256 commands and keeps a planning margin of 32. Six helpers prepare resource tables ahead of execution. The limit counts commands within the emulator.
- Prepared draw and dispatch work can reuse resource lookups after validation. The renderer reduces descriptor copying and repeated target acquisition, image transition scans and buffer mapping. The event guard tracks relevant memory changes and falls back to full checks when necessary.
- Direct Auto selects suitable memory ranges for direct access. A new check rejects costly buffer transitions before synchronization. Changes to mapped memory, readback chains, buffer reuse and allocation headroom build on the ReBAR support in v0.2.1.
- Presentation uses a dedicated queue where available. Video output pacing and shorter render lock holds reduce interference between display and command processing. Uneven frame delivery can still occur.

### Shader preparation and caching

- Shader translation now reuses intermediate code on disk and in RAM. Updated resource tracking, constant propagation, dead code and lane handling reduce redundant translation work. The Vulkan backend also changes how it builds memory operations and handles resource barriers.
- The launcher can prepare shaders from the included hints. The renderer loads graphics plans and variants into memory, prepares pipelines by scene and manages compute packages separately. The default profile leaves the old fixed list of 8,000 startup pipelines off.
- In the warmed benchmark cache we observed 10,802 intermediate programs, 8,480 graphics variants and 7,199 plans. These are different caches. The package supplies hints and lookup indexes. It builds the actual cache locally and work may still be needed when an effect first appears.

### Image quality, stability and memory

- Revised wet-surface clearing and view normalization address stale data on wet materials. Texture handling now checks the layout of single-channel targets, offsets at the first mip level and access to layer zero in large arrays.
- The renderer checks large texture expansions before allocation, accounts for memory headroom and records unusual growth. A targeted tiled-decal check skips unused entries without rewriting the shared descriptor table. These safeguards cover known cases. They cannot rule out every large allocation or screen artifact.
- Depth selection for frame generation now accounts for the character depth and stencil format. Other work covers depth copies, image reuse, shadow diagnostics and the transition between gameplay and cinematic rendering.

### Build and distribution

Both emulator builds use a fresh profile trained in Gate, Village and Field. The opening cinematic was measured separately. The launcher is shared between the packages and excludes the developer save manager. The two builds preserve the public fork's GPL-2.0 license and third-party notices.

## Installation and known issues

1. Back up your saves and settings. Extract one complete archive into a new writable folder. Keep your previous installation for rollback.
2. Run **launcher.exe** and select your own game directory containing **eboot.bin** and **sce_sys**. No game, firmware, saves or machine-specific pipeline binaries are included.
3. In **Shaders**, import the bundled **.kyhints** file and let precompilation finish. Keep the two lookup files under **_PipelineCache**. Select **Play** when ready.
4. Start with the normal settings. If a problem repeats, enable only the relevant Debug options, restart the game and record the location and time. Detailed logging can slow the game down.

Camera cuts, new effects and scene changes can still cause long pauses. Performance during movement may differ from standing still. Intermittent transparent bands, shadow artifacts and high video memory usage remain under investigation. Optional effect reductions can change the image. Back up saves before testing other game versions.

[Player guide and build settings](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.0/README-YOTEI.md) · [Changed files](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.0/docs/MODIFICATIONS-v0.5.0.md) · [Previous release](https://github.com/damalama487-ops/KytyPS5-Yotei/releases/tag/v0.2.1)

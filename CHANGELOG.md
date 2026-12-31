# Changelog — KytyPS5-Yotei

All notable changes in this fork relative to `Erlou93/KytyPS5-Erlou` (`v0.1.6`).

## [v0.5.1] — 2026-12-31

- Enabled lighter cloth contact, reduced surface particles, a one-eighth particle limit, staggered lighting updates, gameplay terrain detail in cutscenes and automatic direct 1440p output for new profiles. Distant NPC cloth simplification stays enabled.
- Preserved existing profile choices and added launcher checks for saved settings and switching output resolution.
- [Settings and opening cutscene results from two diagnostic control runs](docs/RELEASE-v0.5.1.md).

## [v0.5.0] — 2026-12-31

- English launcher with effect descriptions, separate gameplay and cinematic controls, profile migration and opt-in Debug logging.
- Graphics scheduling, resource preparation, draw reuse, direct memory access and presentation pacing updates.
- Local shader translation cache, graphics variants and plans in RAM, scene-specific pipeline loading and compute package preparation.
- Optional DLSS, frame generation and Reflex controls. Updated wet surfaces, texture views, decals, depth and memory safeguards.
- Refreshed AVX2 and Zen 5 builds with PGO and ThinLTO. [Full notes and performance compared with v0.2.1](docs/RELEASE-v0.5.0.md).

## [v0.2.1] — 2026-12-19

### Added
- Official public fork at `damalama487-ops/KytyPS5-Yotei` (GPL-2.0) with full upstream attribution (`Kyty` → `KytyPS5` → `KytyPS5-Erlou` → `KytyPS5-Yotei by damaLama487`).
- New styled **`Controls`** page in the unified launcher sidebar:
  - **Vibration intensity** slider (`0–100%`, DualSense + Xbox/SDL via `controller_vibration_intensity`).
  - **Controller speaker volume** slider (`0–100%`).
  - **Lightbar color** (`#RRGGBB`) and **Audio input (microphone)** fields.
  - Embedded high-contrast **Button & Key Bindings** table with `Custom keyboard…`, `Custom gamepad…`, `Clear`, and `Reset defaults`, preserving `GyroHoldModifier`, `TouchPadSwipeModifier`, mouse sensitivity, Xbox rumble floor, `Kyty.ini` compatibility, and `--export-input-mapping`.
- Added **Enable HDR10 output**, **Auto-hide cursor**, and **Skip startup notice screens** toggles to the **Display** page.
- Configurable ReBAR download threshold (`KYTY_PERF_BAR_LIMIT_KIB`, clamped `[4, 4096] KiB`, default `1024 KiB`) in `BufferCache::BarMaxBytes()`.
- Dual release packaging: universal **`win64-x86-64-v3`** (PGO + ThinLTO) and **`win64-znver5`** (Ryzen 9000, PGO + ThinLTO), both shipping `hints/PPSA26344_02.002.000.kyhints` and complete `LICENSE` / `LICENSES/` notices.

### Changed
- Rebranded launcher to `v0.2.1` (`by damaLama487`) and pointed repository & release-update URLs to `damalama487-ops/KytyPS5-Yotei`.
- Streamlined the Play page for this single-game fork: hid the legacy 7-icon toolbar and search bar; removed user-facing entries to the old unstyled `Global settings`, `Edit game settings`, and popup `InputMappingDialog` dialogs.
- Updated `yotei_perf_pack` defaults to `v0.2.1` (`KYTY_BAR_READS=1`, `KYTY_PERF_BAR_LIMIT_KIB=1024`, `KYTY_GPU_THREAD_CPUS=off`, `KYTY_BDA_MAPTIME_SPAN=128`, `KYTY_BDA_MAPTIME_UPFRONT=0`, `KYTY_DIAG_OCCLUSION_DUMP=0`, `KYTY_PERF_SPIRV_OPT_DISK_CACHE=1`).
- Performance gain over `v0.2.0` (`BAR=0`) in 4-scene ABBA (`1080p→1440p`, RTX 4070 Ti SUPER, 9800X3D): Village **+6.80%** (`20.64 → 22.04 FPS`), Gate **+9.94%** (`25.94 → 28.52 FPS`), Field **+8.13%** (`25.73 → 27.83 FPS`), NewGameCutscene **+3.57%** (`12.31 → 12.74 FPS`, hitches ≥80 ms `369/370 → 228/296`).

## [v0.2.0] — 2026-12-19

### Added
- `KYTY_PERF_DIRECT_SUBWORD_STORE=1` (direct 8/16-bit `OpStore` replacing subword atomics).
- `KYTY_PERF_AC_META_HOIST=1` (hoisted buffer `OpAccessChain + OpArrayLength` metadata).
- `KYTY_PERF_BUFFER_ADDR_REUSE=1` (validated `BufferByteAddress` bounds reuse).
- `KYTY_PERF_ZERO_STAGING_DEPTH=1` (single-pass `gpu_depth_to_r32.comp` / `gpu_r32_to_depth.frag`).
- `KYTY_PERF_VRR_IMMEDIATE_FLIP=1` (event-driven immediate flip preserving 60 Hz guest ticks).
- `KYTY_PERF_SPIRV_OPT` + `KYTY_PERF_SPIRV_OPT_DISK_CACHE=1` (persistent `.spvopt` disk cache).
- Per-hash Wave64 tuning (`KYTY_PERF_WAVE64_FORCE_PAIR`, `KYTY_PERF_WAVE64_FORCE_LANES`).
- `KYTY_BDA_MAPTIME_SPAN=128` (`KYTY_BDA_MAPTIME_UPFRONT=0`), reducing `bda_import_ms` to `2345–2815 ms`.
- `GyroHoldModifier` hold-to-emulate-gyro support alongside `TouchPadSwipeModifier`.
- `clang-cl` ThinLTO + PGO (`KYTY_EMULATOR_IPO`, `KYTY_PGO_MODE`, `KYTY_MARCH`).
- Binary compatibility with `v0.1.6` `.kyhints` and `.journal` (`11,969 / 11,969` hints, `0` mismatches).
- Disabled `KYTY_DIAG_OCCLUSION_DUMP=0` and `shader_validation_enabled=false` by default.

## [v0.1.6] — Upstream Base (`Erlou93/KytyPS5-Erlou`)

- Missing-faces fix (`readback_linear_images = true` by default).
- Tessellation enabled by default and pixel helper-lane preservation in `EXEC`.
- 4-byte GPU read wait fix, lock backoff, ownership check fix (CarRamRod-963), dynamic GPU core pinning, initial shader precompilation and `.kyhints` (`11,969` shaders / `16,117` pipelines).

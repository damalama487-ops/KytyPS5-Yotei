# KytyPS5 Yōtei v0.5.1

[Windows downloads](https://github.com/damalama487-ops/KytyPS5-Yotei/releases/tag/v0.5.1) · [Player guide](README-YOTEI.md) · [Changes and benchmark details](docs/RELEASE-v0.5.1.md) · [Changelog](CHANGELOG.md)

This fork focuses on **Ghost of Yōtei 02.002.000 (PPSA26344)**. Choose AVX2 for most supported PCs or znver5 for AMD Zen 5. Both packages include the English launcher. Supply your own game files.

### New profile defaults in v0.5.1

New profiles use lighter cloth contact, a one-eighth particle limit and fewer surface particles. They spread out lighting updates, keep gameplay terrain detail in movies and simplify clothing on distant characters. Direct 1440p output starts enabled when the display setting allows it. Existing profiles keep their saved choices.

**Opening cutscene** · Two control runs on a separate diagnostic build reached 25.99 and 27.34 FPS over the first 82 seconds (26.67 FPS mean). These runs used simpler cloth contact and original distant NPC cloth. The final v0.5.1 packages were not benchmarked. [Setup and both measurement windows](docs/RELEASE-v0.5.1.md)

### Historical comparison of v0.5.0 and v0.2.1

| Scene | 0.2.1 FPS | 0.5.0 AVX2 FPS | Change | 0.5.0 Zen 5 FPS | Change |
| --- | ---: | ---: | ---: | ---: | ---: |
| Gate | 28.52 | 33.63 | +17.9% | 33.54 | +17.6% |
| Village | 22.04 | 28.28 | +28.3% | 28.41 | +28.9% |
| Field | 27.82 | 31.61 | +13.6% | 31.56 | +13.4% |
| Opening | 12.74 | 19.69 | +54.5% | 19.80 | +55.4% |

Warm-cache tests on a Ryzen 7 9800X3D and RTX 4070 Ti SUPER. The release candidate used DLSS Quality and reduced particle effects. The older profile used default output without DLSS. These results reflect **different play profiles**. See [settings, frame times and the 82-second opening comparison](docs/RELEASE-v0.5.0.md) before comparing hardware.

## Installation and known issues

1. Back up your saves and settings. Extract one complete archive into a new writable folder. Keep your previous installation for rollback.
2. Run **launcher.exe** and select your own game directory containing **eboot.bin** and **sce_sys**. No game, firmware, saves or machine-specific pipeline binaries are included.
3. In **Shaders**, import the bundled **.kyhints** file and let precompilation finish. Keep the two lookup files under **_PipelineCache**. Select **Play** when ready.
4. Start with the normal settings. If a problem repeats, enable only the relevant Debug options, restart the game and record the location and time. Detailed logging can slow the game down.

Camera cuts, new effects and scene changes can still cause long pauses. Performance during movement may differ from standing still. Intermittent transparent bands, shadow artifacts and high video memory usage remain under investigation. Optional effect reductions can change the image. Back up saves before testing other game versions.

## Practical settings

- **Graphics & Profiles** lets you trade shadow distance and scene detail for frame time. Try the default queue profile first.
- **Cutscenes** controls detail and effects during cinematics. Keep Performance Mode 2 retains the gameplay detail policy. New profiles enable lighter cloth contact in cutscenes.
- **Cloth and hair** and **Fabric properties** affect animation and physics. Changing drag or gravity changes the look of the simulation.
- **Particles** controls how dense surface effects can get. New profiles cap particle counts and skip selected emitters. These changes can be visible in smoke, sparks and other effects.
- **Debug** is for short problem captures. Leave the five detailed switches off for normal play. F2 displays performance. The log still records basic frame statistics and video memory alerts.
- **Controls** retains remapping and controller settings from v0.2.1.
- **Upscaling** uses FSR 3 when DLSS is unavailable. For optional DLSS Super Resolution, point the launcher to a trusted runtime folder containing `nvngx_dlss.dll`. Frame generation requires compatible hardware and the additional Streamline runtime. Keep it off when comparing rendering speed.

## Building the Windows release

Start from the [v0.5.1 source](https://github.com/damalama487-ops/KytyPS5-Yotei/tree/v0.5.1) with the dependencies described in the [upstream build notes](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.1/README.md). Dependency directories may need to be populated separately if you use a source archive. The release was built with the Visual Studio 2022 x64 toolchain, clang-cl, Ninja, CMake and Qt 6.7.2.

| Setting | Release value |
| --- | --- |
| CMAKE_BUILD_TYPE | Release |
| KYTY_BUILD_LAUNCHER | ON for the shared AVX2 launcher |
| KYTY_LAUNCHER_DEV_PAGE | OFF |
| KYTY_ENABLE_DLSS_NGX | ON for runtime loading |
| KYTY_EMULATOR_IPO | ON for ThinLTO |
| KYTY_MARCH | empty for AVX2 or znver5 for Zen 5 |
| CMAKE_CXX_FLAGS | /arch:AVX2 /clang:-ffp-contract=off /Oy- |
| KYTY_PGO_MODE | Use with KYTY_PGO_DATA set to a matching LLVM profile |

For a local build without a matching profile, omit the PGO settings and use a clean build directory. Build the `kyty_emulator` and `launcher` targets. The published builds used a profile trained in Gate, Village and Field. Profile-guided optimization can help or hurt different scenes.

## Credits and licensing

- **License:** **GPL-2.0** (see [`LICENSE`](LICENSE) and [`LICENSES/`](LICENSES/) for third-party notices including Qt LGPL-3.0, MIT, GPL-3.0, and OFL-1.1 fonts).
- **Authorship chain:** [Kyty](https://github.com/InoriRus/Kyty) by InoriRus → [KytyPS5](https://github.com/KytyPS5/KytyPS5) → [KytyPS5-Erlou](https://github.com/Erlou93/KytyPS5-Erlou) by Erlou93 → **KytyPS5-Yotei** fork by **damaLama487**.


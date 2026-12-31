# KytyPS5 Yōtei v0.5.1

**New profiles start with lighter cutscene cloth, fewer surface particles and direct 1440p output on supported displays.** This update changes the launcher's starting settings for Ghost of Yōtei 02.002.000 (PPSA26344). It keeps the rendering code and PGO training data from v0.5.0.

Download **one** Windows ZIP below. Choose **AVX2** for most compatible Intel and AMD systems, or **znver5** for AMD Zen 5. Both include the same English launcher. Extract into a new writable folder, launch **launcher.exe** and select your own game files. Back up your saves and settings before upgrading.

## Seven settings for a new profile

| Experimental tab | Setting | Starting value |
|---|---|---|
| Cloth and hair | Simpler contact in cutscenes | On |
| Cloth and hair | Clothing and hair motion | Simplify distant characters in movies |
| Cutscenes | Reduce surface particles | On |
| Cutscenes | Spread lighting updates | On |
| Cutscenes | Use gameplay terrain detail | On |
| Particles | Particle limit | One eighth |
| Graphics & Profiles | Use 1440p output | On at 2560×1440 or below |

**Existing profiles keep their saved choices.** To match these settings, select the values above. Distant character simplification was already enabled on fresh v0.5.0 installs. The other six settings are new defaults. You can change them individually. Direct 1440p pauses above 2560×1440 and resumes when the output fits again. The internal render resolution remains 1920×1080 by default.

Cloth still moves, but simpler contact can let fabric pass through nearby objects. The particle cap also applies during gameplay. Lighting, terrain and particle effects can look different. Detailed Debug logging stays off by default.

## Opening cutscene measurements

The two control runs averaged **26.67 FPS over the first 82 seconds**. They came from a separate diagnostic build with lighter cloth enabled and experimental shader module precreation disabled. **The final v0.5.1 downloads were not benchmarked.** The controls used the original distant NPC cloth setting. They also used a different PGO profile and extra tracing. The figures describe the tested setup, so the difference from earlier builds cannot be attributed to this release alone.

| Run | First 82 seconds | Frames ≥100 ms | 960 frames after skipping 240 |
|---|---:|---:|---:|
| A1 | 25.99 FPS | 6 | 24.78 FPS |
| A2 | 27.34 FPS | 8 | 25.68 FPS |
| Mean of the two runs | **26.67 FPS** | 7 | **25.23 FPS** |

The 82-second window covers the same time span in both runs. The 960-frame window follows the earlier release comparison method and covers a different amount of time at each frame rate. Long frames are included. Both runs still had a pause of about 354 ms.

Ryzen 7 9800X3D, RTX 4070 Ti SUPER, 1920×1080 to 2560×1440, DLSS Quality, frame generation and Reflex off. Both runs used the same fixed effect seed, a one-eighth particle cap and nine skipped surface emitters. For reference, the v0.5.0 release candidate with standard cloth averaged 20.57 FPS on AVX2 and 20.67 FPS on Zen 5 in the 82-second window.

[Per-run data](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.1/docs/performance-v0.5.1.tsv) · [Player guide](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.1/README-YOTEI.md) · [Earlier benchmarks](https://github.com/damalama487-ops/KytyPS5-Yotei/blob/v0.5.0/docs/RELEASE-v0.5.0.md) · [Previous release](https://github.com/damalama487-ops/KytyPS5-Yotei/releases/tag/v0.5.0)

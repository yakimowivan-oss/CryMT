# CryMT

Multithreaded rendering, a DirectX 12 back end, selectable anti-aliasing (DLAA / FSR / TAA / SMAA T2x), global illumination, PBR and water simulation for **Crysis (2007)** (1.2.1, 64-bit, build 6156) and **Crysis Wars** (1.5, 64-bit, build 6729).

CryMT is a runtime modification. `Bin64\dbghelp.dll` loads `CryMT.dll` (or `CryMT_Wars.dll` on Crysis Wars) whenever the game starts, and CryMT changes the engine in memory, so no game file is replaced (apart from the generated shader patch pak `Game\zzCryMT.pak` for DirectX 12 modes). It was made by reverse engineering the shipped binaries. Leaked engine source code was not used.

- **Players:** download builds and the launcher from **[CryMT-Releases](https://github.com/yakimowivan-oss/CryMT-Releases)**.
- **Developers:** this repository has the source. See [BUILDING.md](BUILDING.md) to build it and [ARCHITECTURE.md](ARCHITECTURE.md) for how it works.

*Русский: CryMT — модификация движка Crysis 1.2.1 (64 бит, сборка 6156) и Crysis Wars 1.5 (64 бит, сборка 6729): рендер в отдельном потоке, свой бэкенд DirectX 12, сглаживание на выбор (DLAA / AMD FSR / TAA / SMAA T2x), глобальное освещение, True PBR v2 и симуляция воды. Готовые сборки и лаунчер лежат в [CryMT-Releases](https://github.com/yakimowivan-oss/CryMT-Releases). Здесь — исходники.*

## What it does

- **Render thread.** Stock Crysis does game logic, scene traversal and every draw on one thread. CryMT moves drawing to its own thread, so the main thread builds frame N+1 while frame N is drawn.
- **D3D12 back end.** The engine's D3D10 calls are recorded into a command stream and executed on CryMT's own D3D12 implementation on a separate thread.
  - Pipeline states are created ahead of time from recipes of earlier runs, and new ones are created in the background.
- **Own render passes.**
  - The z-prepass draws batches of objects with per-object constants computed off the render thread.
  - The general pass merges draws the engine kept separate.
- **Selectable anti-aliasing.** NVIDIA DLAA (via Streamline), AMD FSR (via FidelityFX API), custom TAA, or SMAA T2x — running on the HDR scene before tone mapping, bloom and the HUD, with dedicated 1P weapon and world motion vectors (including ADS FOV compensation).
- **Global illumination & shadows**, added through a shader patch generated from the player's own `Shaders.pak`:
  - GI v3: voxel grids (4 cascades) around the camera filled from scene geometry + DDGI-style probes and screen-space visibility-bitmask GI;
  - GTAO and analytical Micro-Shadowing (Jimenez, SIGGRAPH 2016) with local GTAO;
  - Bend Studio Screen Space Shadows (with a soft foliage/grass profile) and NearCS compute contact shadows + denoiser for 1P weapon, arms, faces, nearby objects, flashlight and bright local lamps;
  - lighting for smoke and dust.
- **Reflections, PBR & skin.**
  - Unified SSR for water and materials (with perceptual/Karis temporal stabilization);
  - dynamic engine environment cube map with HDR prefiltering and VisArea box projection indoors;
  - True PBR v2 (`.pbr` sidecar materials) and improved Skin PBR (`HumanSkin.cfx`).
- **Ocean, river & fog.**
  - Interactive surf and foam fluid simulation (Ocean & River Fluid);
  - volumetric fog with GI and sun shadows, plus half-res depth-aware sun rays for both global level fog and local `FogVolume` entities (fully compatible with stock `.lua`/`.cry` levels);
  - triangular PDF debanding before 8-bit output and optional world-space flora color/wetness variation.
- **Quality of life & tooling.**
  - Borderless fullscreen, pause on focus loss, background save writing, crash reporter, procedural vegetation frame budget, RenderDoc frame capture;
  - CryMT Shader SDK v1 (`crymt_mod.ini`) for mod compatibility;
  - Sandbox X editor integration (`CRYMT_EDITOR=1`: D3D12, GI and DLAA in the main viewport);
  - in-game debug panel (`Num/`, 8 tabs, RU/EN) and live `crymt_gictl` console command.
- **Launcher v2.**
  - WebView2 window with an HTML UI (5 themes, launch arguments, mod selector) that writes `CryMT.ini`.
  - Signed updates from GitHub releases, with rollback.

## Repository layout

| Path | What |
|---|---|
| `src/crymt` | `CryMT.dll` / `CryMT_Wars.dll`: render thread, D3D layer, D3D12 back end, AA, GI, NearCS, PBR, water, fog |
| `src/crymt_wars` | generated Crysis Wars (build 6729) sources produced by `tools/build_wars.py` |
| `src/crymt/proxy` | `Bin64\dbghelp.dll`: loads CryMT at game start and forwards dbghelp to the system copy |
| `src/crymt/settings` | GI/DX12 shader patcher (`--gi-install` / `--gi-remove` in `CryMTLauncher.exe`) into `Game\zzCryMT.pak` |
| `src/crymt/report` | `CryMTReport.exe`: crash reports |
| `src/launcher` | `CryMTLauncher.exe` (WebView2 host) and `ui/`, where `options.js` describes every setting |
| `src/launcher/sign` | `CryMTSign.exe`: release signing (ECDSA P-256) |
| `tools/build_wars.py` | address mapping & generation of `src/crymt_wars` for Crysis Wars 6729 |
| `tools/prof` | profiling, capture and check scripts used during development (paths are the author's) |
| `tools/release` | `make_release.ps1`, package readmes, release notes |

## License

GNU General Public License v3.0, see [LICENSE](LICENSE).

**Additional permission under GNU GPL version 3 section 7.** You may modify this Program, or any covered work, by linking or combining it with any of the following, or with modified versions of them, containing parts covered by the terms of their own licenses:

- the binaries of Crysis and CryEngine 2;
- the NVIDIA Streamline and NVIDIA DLSS runtime libraries;
- the AMD FidelityFX SDK runtime libraries (`amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`);
- Microsoft WebView2.

The licensors of this Program grant you additional permission to convey the resulting work.

Crysis and CryEngine are trademarks of Crytek. This repository contains no game files or game source code. The shader patch holds only CryMT's own code and short anchor lines to find its place in the player's own copy of the shaders.

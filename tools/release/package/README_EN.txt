CryMT v23 for Crysis (2007): multithreaded rendering, DirectX 12, selectable AA, GI v3, NearCS, PBR & volumetric fog
====================================================================================================================

What it is
----------
CryMT is a runtime modification of Crysis 1.2.1 (64-bit, build 6156) and Crysis Wars 1.5
(64-bit, build 6729). It was made by reverse engineering the shipped game binaries, without
engine source code.

Bin64\dbghelp.dll loads CryMT.dll (or CryMT_Wars.dll on Crysis Wars) whenever the game starts,
and CryMT then changes how the engine works, in memory only. No game file is replaced. The
exception is the DirectX 12 modes: they add a Game\zzCryMT.pak with edits to the game's
shaders (a small pak without GI, the full one with GI).

  * Multithreading: the renderer runs on its own thread while the main thread builds the next frame.
  * DirectX 12: its own back end instead of D3D10, with pipeline states created ahead of time
    (no first-use stutter).
  * Anti-aliasing of your choice: NVIDIA DLAA (needs an RTX card), AMD FSR, TAA or SMAA T2x,
    with separate 1P weapon and world motion vectors (including ADS FOV compensation).
  * Global illumination (GI v3): bounced light and occlusion from the surroundings (voxels and
    probes around the camera), GTAO, Micro-Shadowing, contact shadows (Bend SSS with a soft
    foliage profile and NearCS + denoiser for 1P weapon, faces, flashlight and bright lamps),
    lit smoke and dust.
  * Reflections & PBR: unified SSR on water and materials, a dynamic environment cube map with
    HDR prefiltering (fitted to the room indoors), True PBR v2 (.pbr materials) and Skin PBR.
  * Water, fog & flora: interactive surf and foam simulation (Ocean & River Fluid), volumetric
    fog with GI and half-res sun rays (global level fog and FogVolume), debanding for the sky
    and dark gradients, world-space flora color and wetness variation.
  * Launcher v2: ready-made modes, 5 themes, launch arguments, every setting with an explanation,
    updates, CryMT Shader SDK v1 support for mods (crymt_mod.ini), and Sandbox X support.
  * In-game debug menu: press Num/ for 8 tabs of live settings (matches the launcher language);
    the crymt_gictl console command is also available.

Requirements
------------
  * Crysis 1.2.1, 64-bit (build 6156): Steam, GOG or disc with patch 1.2.1.
    Crysis Wars 1.5 (build 6729): in test builds only for now; the loader picks CryMT_Wars.dll
    itself. Warhead and Remastered are not supported.
  * c1-launcher as Bin64\Crysis.exe (GOG installs it): https://github.com/ccomrade/c1-launcher/releases
    v7 (GOG's) and v8 both work. Only v8 fixes the 64-bit game's crashes with memory above
    4 GB; with an older one CryMT applies its own fix.
  * Windows 10/11 64-bit. The launcher needs the Microsoft Edge WebView2 Runtime, which is
    already part of an updated Windows 10 or 11.
  * DLAA needs an NVIDIA RTX card. Everything else works on any DirectX 12 card.
  * The Windows Vista compatibility mode (GOG's installer sets it) slows the game down with
    CryMT. The launcher finds it and offers to remove it.

Install
-------
  1. Unpack the archive into the game folder (where Bin64 is).
  2. Start CryMT\CryMTLauncher.exe, pick a mode and press Play.

Mods: put the mod into the game's Mods folder and pick it on the launcher's home page (Mod).
Play starts the game with -mod <name>. For mods using CryMT Shader SDK v1, add
Mods\<ModName>\crymt_mod.ini ([CryMTMod] section) so GI stays enabled; otherwise GI turns
off automatically if a mod overrides shaders patched by GI. The Editor button (with the Mod
SDK installed) opens Sandbox Editor with the chosen mod and with CryMT (DirectX 12, GI and
DLAA in the main viewport); "Editor w/ CryMT" turns CryMT off for the editor. An editor
started outside the launcher runs without CryMT.

Starting the game the usual way (Steam, shortcut, a mod's .bat) works too. It then uses
CryMT\CryMT.ini, which the launcher writes.

Modes
-----
  Vanilla      - the game as it is; CryMT is not loaded.
  MT only      - multithreading on the stock renderer, the picture unchanged
                 (fine for mods with their own shaders).
  MT + DX12    - our DirectX 12 renderer, the picture as in the original; anti-aliasing of your choice.
  Full         - the same plus global illumination, GTAO, contact shadows, reflections,
                 volumetric fog, lit smoke.

Updates
-------
The launcher takes builds from the releases of https://github.com/yakimowivan-oss/CryMT-Releases
(Updates tab; test builds in the Test channel).
  * Before installing, it checks the signature of the file list and the SHA-256 of every file.
  * Replaced files are kept in CryMT\backup, so "Rollback" brings the previous version back.
  * An update never overwrites CryMT.ini. When CryMT changes one of its own defaults, the
    launcher fixes the old line once and says so.

Uninstall
---------
Delete Bin64\dbghelp.dll, the CryMT folder and Game\zzCryMT.pak.

License
-------
CryMT is licensed under the GNU GPL 3.0. Source: https://github.com/yakimowivan-oss/CryMT
Third-party components and their licenses are listed in CryMT\licenses.

Crysis is (c) Crytek. The archive contains no game files; you need your own legal copy.

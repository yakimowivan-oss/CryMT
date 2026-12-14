"""Clean-room audit and SDK migration helper for Crysis mod shaders.

Usage:
  python tools/mod_shader_audit.py --game D:\\Games\\Crysis --mod MaximumBrutality --report --sdk-hints
  python tools/mod_shader_audit.py --game D:\\Games\\Crysis --mod MaximumBrutality --prune-stock [--apply]
  python tools/mod_shader_audit.py --game D:\\Games\\Crysis --mod MaximumBrutality --patch-mod
  python tools/mod_shader_audit.py --game D:\\Games\\Crysis --mod MaximumBrutality --write-manifest [--apply]

By default runs strictly read-only (dry-run). Pass --apply only when modifying files on disk.
"""

import argparse
import difflib
import os
import re
import sys
import zipfile
from pathlib import Path

# 24 CryFX files patched by CryMT (Settings.cpp:6536-6559)
CRYMT_PATCHED = {
    "shaders/hwscripts/cryfx/fraglib.cfi": ("CryMT_GI.cfi, CryMT_SSS.cfi, CryMT_EnvPBR.cfi", "Core GI, GTAO/SSAO mix, Bend SSS, PBR-lite / True PBR v2"),
    "shaders/hwscripts/cryfx/terrain.cfx": ("CryMT_GI.cfi, CryMT_Water.cfi", "Terrain GI ambient, baked AO fade, shore wetness"),
    "shaders/hwscripts/cryfx/shadowmaskgen.cfx": ("CryMT_SSS.cfi", "Jitter-aware shadow mask & contact shadow composition"),
    "shaders/hwscripts/cryfx/commonzpass.cfi": ("CryMT_ZPass.cfi", "Foliage mask & wind-bent vegetation motion vectors"),
    "shaders/hwscripts/cryfx/particles.cfi": ("CryMT_Fog.cfi", "Particle GI volume (CryMT_PVolAt) + bias mask"),
    "shaders/hwscripts/cryfx/metal.cfx": ("CryMT_EnvPBR.cfi", "Environment mip roughness level & MatSSR targets"),
    "shaders/hwscripts/cryfx/vegetation.cfx": ("CryMT_GI.cfi", "Sky GI under canopy & terrain color tint"),
    "shaders/hwscripts/cryfx/water.cfx": ("CryMT_Water.cfi", "Ocean fluid SWE waves, shore surf, foam, water SSR & shadows"),
    "shaders/hwscripts/cryfx/watervols.cfx": ("CryMT_Water.cfi", "River/lake fluid waves, SSR & sun visibility"),
    "shaders/hwscripts/cryfx/modificatorvt.cfi": ("CryMT_ZPass.cfi", "Previous-frame wind bending (CryMT_PosBentBefore)"),
    "shaders/hwscripts/cryfx/commonmotionblurpass.cfi": ("CryMT_Motion.cfi", "Exact object motion vectors for DLAA/FSR/TAA"),
    "shaders/hwscripts/cryfx/postprocess.cfx": ("CryMT_Fog.cfi", "Volumetric GI in global fog + Khronos/AgX tone mapping"),
    "shaders/hwscripts/cryfx/humanskin.cfx": ("CryMT_EnvPBR.cfi, CryMT_SSS.cfi", "Pre-integrated skin SSS LUT + dual-lobe specular + visor shadows"),
    "shaders/hwscripts/cryfx/eye.cfx": ("CryMT_SSS.cfi", "Eye highlight/SSS consistency"),
    "shaders/hwscripts/cryfx/watersurface.cfx": ("CryMT_Water.cfi", "Water surface reflection consistency"),
    "shaders/hwscripts/cryfx/shadelib.cfi": ("CryMT_EnvPBR.cfi", "GGX BRDF helpers, CryMT_PbrSampState, POM"),
    "shaders/hwscripts/cryfx/illum.cfx": ("CryMT_EnvPBR.cfi, CryMT_Water.cfi", "True PBR v2 composition, emissive, PBR lights, wetness, MatSSR"),
    "shaders/hwscripts/cryfx/cloth.cfx": ("CryMT_EnvPBR.cfi", "Cloth roughness env level & MatSSR targets"),
    "shaders/hwscripts/cryfx/wetlayer.cfx": ("CryMT_Water.cfi", "Rain/shore wetness reflection & MatSSR targets"),
    "shaders/hwscripts/cryfx/commonrainpass.cfi": ("CryMT_API.cfi", "Pixel-smooth rain layer falloff"),
    "shaders/hwscripts/cryfx/ambientocclusion.cfx": ("CryMT_GI.cfi", "GTAO/SSAO integration"),
    "shaders/hwscripts/cryfx/fogvolume.cfx": ("CryMT_Fog.cfi", "Local FogVolume GI & sun cascade shadows"),
    "shaders/hwscripts/cryfx/watervolume.cfx": ("CryMT_Water.cfi", "Underwater volume sun cascade shadows"),
    "shaders/hwscripts/cryfx/commoncausticspass.cfi": ("CryMT_Water.cfi", "Caustics pass sun visibility"),
}

# Representative anchors from src/crymt/settings/Settings.cpp for --patch-mod readiness check
ANCHORS = {
    "shaders/hwscripts/cryfx/fraglib.cfi": ['#include "CommonRAM.cfi"', "void frag_final_composition( inout fragPass pPass, inout half3 cFinal )"],
    "shaders/hwscripts/cryfx/terrain.cfx": ["AmbientOp.xyz * IN.Color.a * (vAO.x * vAO.y * vAO.w)); // ambient"],
    "shaders/hwscripts/cryfx/shadowmaskgen.cfx": ["    P0 = CalcHomogeneousPos(SceneDepth, IN.WPos.xy);"],
    "shaders/hwscripts/cryfx/commonzpass.cfi": ["pixout Common_ZPassPS(vert2fragZ IN)"],
    "shaders/hwscripts/cryfx/particles.cfi": ["pixout ParticlePS(v2f IN)"],
    "shaders/hwscripts/cryfx/metal.cfx": ["void frag_custom_begin(inout fragPass pPass)"],
    "shaders/hwscripts/cryfx/vegetation.cfx": ["  if (LightsNum_DB)"],
    "shaders/hwscripts/cryfx/water.cfx": ["// Anisotropic not working ..\nsampler2D oceanBumpMapSampler", "pixout WaterPS(v2fWater IN)"],
    "shaders/hwscripts/cryfx/watervols.cfx": ["pixout WaterSurfacePS(v2fReflect IN)"],
    "shaders/hwscripts/cryfx/modificatorvt.cfi": ["float4 Pos_VS_Terrain("],
    "shaders/hwscripts/cryfx/commonmotionblurpass.cfi": ["pixout Common_MotionBlurPassPS("],
    "shaders/hwscripts/cryfx/postprocess.cfx": ["void FogPassCommon ("],
    "shaders/hwscripts/cryfx/humanskin.cfx": ["void frag_custom_end(inout fragPass pPass"],
    "shaders/hwscripts/cryfx/illum.cfx": ["void frag_custom_lighting("],
    "shaders/hwscripts/cryfx/shadelib.cfi": ["//////////////////////////////// Cook-Torrance model ////////////////////////"],
    "shaders/hwscripts/cryfx/fogvolume.cfx": ["sampler2D sceneDepthSampler = sampler_state"],
    "shaders/hwscripts/cryfx/watervolume.cfx": ["sampler2D sceneDepthSampler = sampler_state"],
}


def norm_lf(data: bytes) -> bytes:
    return data.replace(b"\r\n", b"\n")


def load_stock_pak(game_dir: Path) -> dict[str, bytes]:
    pak_path = game_dir / "Game" / "Shaders.pak"
    if not pak_path.is_file():
        sys.exit(f"Stock Shaders.pak not found: {pak_path}")
    stock: dict[str, bytes] = {}
    with zipfile.ZipFile(pak_path, "r") as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            rel = info.filename.replace("\\", "/").lower()
            stock[rel] = zf.read(info.filename)
    return stock


def resolve_mod_dir(game_dir: Path, mod_arg: str) -> Path:
    p = Path(mod_arg)
    if p.is_dir():
        return p
    cand = game_dir / "Mods" / mod_arg
    if cand.is_dir():
        return cand
    sys.exit(f"Mod folder not found: {mod_arg} (checked {cand})")


def collect_mod_shaders(mod_dir: Path) -> tuple[dict[str, tuple[Path, bytes]], dict[str, list[tuple[str, bytes]]]]:
    loose: dict[str, tuple[Path, bytes]] = {}
    shaders_root = mod_dir / "Game" / "Shaders"
    if shaders_root.is_dir():
        for root, _, files in os.walk(shaders_root):
            for fn in files:
                full = Path(root) / fn
                rel = ("shaders/" + full.relative_to(shaders_root).as_posix()).lower()
                loose[rel] = (full, full.read_bytes())
    pak_entries: dict[str, list[tuple[str, bytes]]] = {}
    game_sub = mod_dir / "Game"
    if game_sub.is_dir():
        for pak in sorted(game_sub.glob("*.pak")):
            with zipfile.ZipFile(pak, "r") as zf:
                for info in zf.infolist():
                    if info.is_dir():
                        continue
                    rel = info.filename.replace("\\", "/").lower()
                    if rel.startswith("shaders/"):
                        pak_entries.setdefault(pak.name, []).append((rel, zf.read(info.filename)))
    return loose, pak_entries


def diff_line_count(a: bytes, b: bytes) -> int:
    la = norm_lf(a).decode("latin1", errors="replace").splitlines()
    lb = norm_lf(b).decode("latin1", errors="replace").splitlines()
    changed = 0
    for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(None, la, lb).get_opcodes():
        if tag != "equal":
            changed += max(i2 - i1, j2 - j1)
    return changed


def suggest_manifest(mod_dir: Path, modified_crymt: list[str], custom: list[str]) -> str:
    custom_lower = {os.path.basename(c).lower() for c in custom}
    mod_pbr = any("pbr" in c for c in custom_lower)
    mod_water = any("water" in c for c in custom_lower)
    lines = [
        "[CryMTMod]",
        "; Set ShaderAPI=1 after migrating shaders to Shaders/HWScripts/CryFX/CryMT/CryMT_*.cfi",
        "ShaderAPI=0",
        "GI=1",
        "ContactShadows=1",
        f"WaterFluid={0 if mod_water else 1}",
        f"TruePBR={0 if mod_pbr else 1}",
        "SkinPBR=1",
        "VolumetricFog=1",
        "MatSSR=1",
        "ToneMap=1",
        "",
    ]
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description="Clean-room CryMT mod shader auditor & SDK helper")
    ap.add_argument("--game", default=r"D:\Games\Crysis", help="Crysis root folder")
    ap.add_argument("--mod", required=True, help="Mod folder name under <game>\\Mods or path")
    ap.add_argument("--report", action="store_true", help="Print categorized shader report")
    ap.add_argument("--sdk-hints", action="store_true", help="Include CryMT Shader SDK v1 hints")
    ap.add_argument("--prune-stock", action="store_true", help="Find (and with --apply delete) stock-identical loose shaders")
    ap.add_argument("--patch-mod", action="store_true", help="Check Settings.cpp anchor compatibility on mod files")
    ap.add_argument("--write-manifest", action="store_true", help="Print (and with --apply write) crymt_mod.ini draft")
    ap.add_argument("--apply", action="store_true", help="Actually apply --prune-stock / --write-manifest")
    args = ap.parse_args()

    if not any([args.report, args.sdk_hints, args.prune_stock, args.patch_mod, args.write_manifest]):
        args.report = True

    game_dir = Path(args.game)
    mod_dir = resolve_mod_dir(game_dir, args.mod)
    stock = load_stock_pak(game_dir)
    loose, pak_shaders = collect_mod_shaders(mod_dir)

    stock_dupes: list[tuple[str, Path]] = []
    modified_stock: list[tuple[str, int]] = []
    custom: list[str] = []
    overlap_crymt: list[tuple[str, int, str]] = []

    for rel in sorted(loose):
        full, data = loose[rel]
        if rel in stock:
            if norm_lf(data) == norm_lf(stock[rel]):
                stock_dupes.append((rel, full))
            else:
                dlines = diff_line_count(stock[rel], data)
                modified_stock.append((rel, dlines))
                if rel in CRYMT_PATCHED:
                    overlap_crymt.append((rel, dlines, "modified"))
        else:
            custom.append(rel)

    for rel, _ in stock_dupes:
        if rel in CRYMT_PATCHED:
            overlap_crymt.append((rel, 0, "stock-dupe"))

    pak_count = sum(len(v) for v in pak_shaders.values())
    print(f"Mod: {mod_dir.name} ({mod_dir})")
    print(f"Loose files under Game\\Shaders: {len(loose)} (plus {pak_count} shader entries in mod .pak files)")
    print(f"  - Identical to stock Shaders.pak: {len(stock_dupes)}")
    print(f"  - Modified stock shaders:         {len(modified_stock)}")
    print(f"  - Custom mod shaders:             {len(custom)}")
    print(f"  - Overlapping CryMT's 24 patches: {len(overlap_crymt)} ({sum(1 for _, _, k in overlap_crymt if k == 'stock-dupe')} stock-dupe, {sum(1 for _, _, k in overlap_crymt if k == 'modified')} modified)")

    if args.report or args.sdk_hints:
        dupe_crymt = [r for r, _, k in overlap_crymt if k == "stock-dupe"]
        if dupe_crymt:
            print("\n[URGENT STOCK DUPES blocking CryMT patches (safe to remove)]:")
            for r in dupe_crymt:
                print(f"  {r}")
        if overlap_crymt:
            print("\n[CRYMT-PATCHED FILES OVERRIDDEN BY MOD]:")
            for rel, dlines, kind in sorted(overlap_crymt):
                hdr, note = CRYMT_PATCHED[rel]
                tag = "STOCK DUPE (delete)" if kind == "stock-dupe" else f"+/-{dlines} lines"
                line = f"  {rel:<48} [{tag}]"
                if args.sdk_hints:
                    line += f" -> {hdr} ({note})"
                print(line)
        if custom and args.sdk_hints:
            sdk_hits = [r for r in custom if b"CryMT_" in loose[r][1] or b"CryMT/" in loose[r][1]]
            print(f"\n[CUSTOM SHADERS] total={len(custom)}, already referencing CryMT={len(sdk_hits)}:")
            for r in sdk_hits:
                incs = re.findall(rb'#include\s+"([^"]*CryMT[^"]*)"', loose[r][1])
                print(f"  {r}  includes={[i.decode('latin1', errors='replace') for i in incs]}")

    if args.patch_mod:
        print("\n[--patch-mod ANCHOR COMPATIBILITY CHECK]:")
        for rel, dlines, kind in sorted(overlap_crymt):
            if kind == "stock-dupe" or rel not in ANCHORS:
                continue
            text = norm_lf(loose[rel][1]).decode("latin1", errors="replace")
            has_sdk = "CryMT/" in text
            missing = [a for a in ANCHORS[rel] if a not in text]
            status = "SDK-INTEGRATED" if has_sdk else ("AUTO-PATCHABLE" if not missing else f"CONFLICT (missing {len(missing)}/{len(ANCHORS[rel])} anchors)")
            print(f"  {rel:<48} {status}")

    if args.prune_stock:
        print(f"\n[--prune-stock] {len(stock_dupes)} stock-identical files:")
        for rel, full in stock_dupes[:15]:
            print(f"  {rel}")
        if len(stock_dupes) > 15:
            print(f"  ... and {len(stock_dupes) - 15} more")
        if args.apply:
            removed = 0
            for _, full in stock_dupes:
                if full.is_file():
                    full.unlink()
                    removed += 1
            print(f"Deleted {removed} stock-identical files.")
        else:
            print("Dry-run only (re-run with --apply to delete).")

    if args.write_manifest:
        draft = suggest_manifest(mod_dir, [r for r, _, k in overlap_crymt if k == "modified"], custom)
        mpath = mod_dir / "crymt_mod.ini"
        print(f"\n[--write-manifest] {mpath}:")
        print(draft)
        if args.apply:
            mpath.write_text(draft.replace("\n", "\r\n"), encoding="utf-8")
            print(f"Wrote {mpath}")
        else:
            print("Dry-run only (re-run with --apply to write file).")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

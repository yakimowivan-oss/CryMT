# CryMT Shader SDK v1

Публичные заголовки CryFX для авторов модов Crysis 1.2.1 (64-bit) и Crysis Wars 1.5.

## Заголовки (`Shaders/HWScripts/CryFX/CryMT/`)
- `CryMT_API.cfi` — определяет `#define CRYMT_SHADER_API_VERSION 1` и `#define CRYMT_ACTIVE 1` (когда активно CryMT).
- `CryMT_GI.cfi` — `CryMT_GI`, `CryMT_GIAmbient`, `CryMT_GISSAOMix`, `CryMT_LeavesSSAOMix`, `CryMT_GITerrainAOMix`, `CryMT_GIBakedMix`.
- `CryMT_SSS.cfi` — `CryMT_SunShadow(mask, screenProj)`, `CryMT_ContactShadow(screenProj)`.
- `CryMT_EnvPBR.cfi` — `CryMT_EnvSampler`, `CryMT_EnvMapActive()`, `CryMT_BoxDir`, `CryMT_SpecAA`, `CryMT_PBRLiteOff`, `CryMT_TruePbrOn`, `CryMT_SkinPbrOn`, `CryMT_PbrRA`, `CryMT_PbrEmissive`.
- `CryMT_Water.cfi` — `CryMT_WaterReflection`, `CryMT_WaterSunVis`, `CryMT_WaterFluid*`, `CryMT_WaterShadow`, `CryMT_ObjWetFactor`.
- `CryMT_Fog.cfi` — `CryMT_PVolAt`, `CryMT_GIParticleAmbient`, `CryMT_GIParticleSun`; с `#define CRYMT_NEED_VFOG 1` до инклюда — `CryMT_VFog`.
- `CryMT_ZPass.cfi` — с `#define CRYMT_NEED_ZPASS 1` после `CommonZPass.cfi`/`ModificatorVT.cfi` — `CryMT_ZPassVS`/`PS`.
- `CryMT_Motion.cfi` — с `#define CRYMT_NEED_MOTION 1` после `CommonMotionBlurPass.cfi` — `CryMT_MotionBlurPassVS`/`PS`. При использовании своей копии `ModificatorVT.cfi` фикс `#ifdef D3D10` (`.xyzw` + `Weights.xz = Weights.zx`) нужен в **обеих** перегрузках `_SkinningPrevPosition` (`SkinQuatL` и `SkinQuatS`).

## Работа на ванили и с CryMT
1. При запуске `-mod <Mod>` движок монтирует архивы `Mods\<Mod>\Game\*.pak` **после** базовых `Game\*.pak`, поэтому файлы в `Mods\<Mod>\Game\` перекрывают `Game\zzCryMT.pak`.
2. Чтобы мод без ошибок запускался **на ванильной игре без CryMT**, запакуйте папку `Shaders` из этого каталога (заглушки `Shaders/HWScripts/CryFX/CryMT/*.cfi`) в архив `Mods\<Mod>\Game\a_CryMT_SDK_Stubs.pak` (или держите распакованными только для ванили; распакованные файлы имеют приоритет над `.pak`, поэтому для совместимости с CryMT используйте именно `.pak` с именем раньше `z...`).
3. При наличии `Mods\<Mod>\crymt_mod.ini` с `ShaderAPI=1` `--gi-install` генерирует `CryMT\paks\zzCryMT_sdk.pak` (содержит только `Shaders/HWScripts/CryFX/CryMT/*.cfi`), а `dbghelp.dll` при старте игры в Full-режиме синхронно кладёт его в `Mods\<Mod>\Game\zzCryMT_sdk.pak` (перекрывает `a_CryMT_SDK_Stubs.pak` по алфавиту и включает `CRYMT_ACTIVE`). При запуске без GI или в ванили `zzCryMT_sdk.pak` из папки мода удаляется, и активными остаются заглушки из `a_CryMT_SDK_Stubs.pak`.

## Манифест `Mods\<ModName>\crymt_mod.ini`
```ini
[CryMTMod]
ShaderAPI=1
; Отключение несовместимых подсистем CryMT (1 = активно, 0 = выкл для этого мода):
GI=1
ContactShadows=1
WaterFluid=1
TruePBR=1
SkinPBR=1
VolumetricFog=1
MatSSR=1
ToneMap=1
```
При `ShaderAPI=1` CryMT Launcher и `dbghelp.dll` сохраняют все включённые эффекты CryMT без принудительного отключения GI.

# Tier 1 Step 3 targeted hidden repro on 12345 (2560x1440, DLAA + GI, D3D12DEBUG + DRED):
# verifies Streamline swap chain upgrade via slUpgradeInterface, live ResizeBuffers (1920x1080 and back),
# early engine range reservation, no D3D10 PatchDxgi in D3D12 mode, and zero D3D12/Streamline errors.
param([string]$Out = 'D:\Games\Crysis-RE\logs\verify_step3_reshade_sl_12345_20261225')
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\run_game.ps1"

if (Test-Path $Out) { Remove-Item $Out -Recurse -Force }
$cmds = 'crymt_waitlevel;c_shakeMult 0;crymt_wait 4;r_Width 1920;r_Height 1080;crymt_wait 4;r_Width 2560;r_Height 1440;crymt_wait 4;quit'
$r = Invoke-GameRun -Mode 'dlaa' -Gi '1' -Map '12345' -GameArgs '-mod MW4Test' -Width 2560 -Height 1440 -Commands $cmds -Out $Out -Env @{ CRYMT_D3D12DEBUG = '1'; CRYMT_DRED = '1' } -Limit 240
"RUN: ExitCode=$($r.ExitCode) Seconds=$($r.Seconds) Hang=$($r.Hang) Crash=$($r.Crash) Problem='$($r.Problem)'"

$d3d12 = Join-Path $Out 'd3d12.txt'
$census = Join-Path $Out 'd3d10_census.txt'
$gameLog = Join-Path $Out 'Game.log'
$focus = Join-Path $Out 'crymt_focus.txt'

foreach ($f in $d3d12, $census, $gameLog, $focus) {
    if (-not (Test-Path $f)) { "MISSING: $f" }
}

if (Test-Path $gameLog) {
    $shErr = @(Select-String -Path $gameLog -Pattern 'Error compiling|Failed to compile|shader.*error' -CaseSensitive:$false |
               Where-Object { $_.Line -notmatch 'HUD_GrenadeDetect' })
    "Game.log shader errors (excl. HUD_GrenadeDetect): $($shErr.Count)"
    $shErr | Select-Object -First 10 | ForEach-Object { "  $($_.Line)" }
}

if (Test-Path $d3d12) {
    $d3dErr = @(Select-String -Path $d3d12 -Pattern 'D3D12 \[')
    "d3d12.txt D3D12 [ count: $($d3dErr.Count)"
    $d3dErr | Select-Object -First 10 | ForEach-Object { "  $($_.Line)" }
    Select-String -Path $d3d12 -Pattern 'streamline: DLSS ready|streamline: freed DLSS|streamline: DLAA \d|swap chain:|ResizeBuffers|swap chain proxy failed|presentCommon\(\) was not observed|still has refcount|Detected base interface|slEvaluateFeature failed' |
        ForEach-Object { "  $($_.Line)" }
}

if (Test-Path $census) {
    Select-String -Path $census -Pattern 'dlss:|memory check|GI targets|GI \d+' | ForEach-Object { "  $($_.Line)" }
}

if (Test-Path $focus) {
    Select-String -Path $focus -Pattern 'engine ranges held|dxgi CreateDXGIFactory redirected' | ForEach-Object { "  $($_.Line)" }
}

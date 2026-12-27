# Stage 2 benchmark & verification for particle object merge hash table (0x38103600 / 0x38103850).
# Modes:
#   -Action verify : runs CRYMT_PARTICLE_VERIFY=1 on ice, island, village, harbor (+ Wars Steelmill smoke)
#   -Action ab     : runs A/B CRYMT_PARTICLE_MERGE=0 vs 1 on ice and island (2 passes, pass 2 counts)
# Preserves D:\Games\Crysis\CryMT\CryMT.ini byte-for-byte, temporarily setting CRYMT_FPSLIMIT=0.
param(
    [ValidateSet('verify', 'ab', 'all')][string]$Action = 'all',
    [string]$Tag = 'particle_s2_20261227',
    [int]$Width = 2560,
    [int]$Height = 1440,
    [int]$Limit = 360
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\run_game.ps1"

$g = 'D:\Games\Crysis'
$ini = "$g\CryMT\CryMT.ini"
$origBytes = [IO.File]::ReadAllBytes($ini)
$origHash = (Get-FileHash $ini -Algorithm SHA256).Hash
$outRoot = "$PSScriptRoot\..\..\logs\$Tag"
New-Item -ItemType Directory -Force $outRoot | Out-Null

$levelCfg = @{
    ice     = @{ Cfg = 'crymt_q_cpu';      Log = 'benchmark_cpu.log' }
    island  = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log' }
    village = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log' }
    harbor  = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log' }
}

function Run-One([string]$Lvl, [string]$SubName, [hashtable]$EnvMap, [string]$Cfg, [string]$LogName, [switch]$Wars) {
    $outDir = "$outRoot\$SubName"
    New-Item -ItemType Directory -Force $outDir | Out-Null
    $base = if ($Wars) { 'D:\Games\Crysis Wars' } else { $g }
    $mtLogs = "$base\CryMT\logs\mt"
    Remove-Item "$mtLogs\crymt_frames.txt", "$mtLogs\crymt_detail.txt" -ErrorAction SilentlyContinue
    if ($Wars) {
        $r = Invoke-GameRun -Wars -Mode dlaa -Gi 0 -Map $Lvl -Commands 'crymt_waitlevel;crymt_wait 8;quit' `
            -Out $outDir -Env $EnvMap -Width $Width -Height $Height -Limit 180 -NormalPriority
    } else {
        $demoLog = "$base\Game\Levels\$Lvl\$LogName"
        $before = if (Test-Path $demoLog) { (Get-Content $demoLog).Count } else { 0 }
        $r = Invoke-GameRun -Mode dlaa -Gi 0 -Map $Lvl -Commands '' -Out $outDir -Env $EnvMap `
            -GameArgs "+exec $Cfg" -Width $Width -Height $Height -Limit $Limit -NormalPriority
        $newLines = @(Get-Content $demoLog -ErrorAction SilentlyContinue | Select-Object -Skip $before)
        if ($newLines.Count -gt 0) {
            [IO.File]::WriteAllText("$outDir\bench.log", ($newLines -join "`r`n") + "`r`n", (New-Object System.Text.UTF8Encoding($false)))
        }
    }
    $pmLine = ''
    if (Test-Path "$outDir\crymt_stats.txt") {
        $m = Select-String -Path "$outDir\crymt_stats.txt" -Pattern '^particleMerge:' | Select-Object -First 1
        if ($m) { $pmLine = $m.Line }
    }
    Write-Output ("[{0,-18}] exit={1} {2}s hang={3} crash={4} prob='{5}'" -f $SubName, $r.ExitCode, $r.Seconds, $r.Hang, $r.Crash, $r.Problem)
    if ($pmLine) { Write-Output "  $pmLine" }
}

try {
    & "$PSScriptRoot\ini_env.ps1" -Key CRYMT_FPSLIMIT -Value 0 -Ini $ini

    if ($Action -eq 'verify' -or $Action -eq 'all') {
        Write-Output "=== VERIFY (CRYMT_PARTICLE_VERIFY=1) ==="
        foreach ($lvl in @('ice', 'island', 'village', 'harbor')) {
            $def = $levelCfg[$lvl]
            Run-One $lvl "verify_$lvl" @{ CRYMT_PARTICLE_VERIFY = '1'; CRYMT_COREPIN = 'auto' } $def.Cfg $def.Log
        }
        Run-One 'multiplayer/IA/Steelmill' 'verify_wars' @{ CRYMT_PARTICLE_VERIFY = '1'; CRYMT_COREPIN = 'auto' } '' '' -Wars
    }

    if ($Action -eq 'ab' -or $Action -eq 'all') {
        Write-Output "=== A/B BENCH (CRYMT_PARTICLE_MERGE=0 vs 1) ==="
        foreach ($lvl in @('ice', 'island')) {
            $def = $levelCfg[$lvl]
            Run-One $lvl "${lvl}_orig" @{ CRYMT_PARTICLE_MERGE = '0'; CRYMT_COREPIN = 'auto'; CRYMT_FRAMELOG = '1' } $def.Cfg $def.Log
            Run-One $lvl "${lvl}_hash" @{ CRYMT_PARTICLE_MERGE = '1'; CRYMT_COREPIN = 'auto'; CRYMT_FRAMELOG = '1' } $def.Cfg $def.Log
        }
    }
} finally {
    [IO.File]::WriteAllBytes($ini, $origBytes)
    $restoredHash = (Get-FileHash $ini -Algorithm SHA256).Hash
    if ($restoredHash -ne $origHash) { throw "CryMT.ini restore hash mismatch! orig=$origHash restored=$restoredHash" }
    Write-Output "CryMT.ini restored byte-for-byte (SHA256=$restoredHash)"
}

if ($Action -eq 'ab' -or $Action -eq 'all') {
    python "$PSScriptRoot\bench_compare.py" $outRoot orig hash ice island
}

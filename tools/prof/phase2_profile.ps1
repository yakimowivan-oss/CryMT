# Phase 2 profiling: clean phase timings (no sampler) + CrySampler2 200 Hz sampling on pass 2
# for ice, harbor, and village on warm PSO cache (2560x1440, Very High, MT + DLAA no GI, NormalPriority).
# Preserves D:\Games\Crysis\CryMT\CryMT.ini byte-for-byte (temporarily CRYMT_FPSLIMIT=0).
param(
    [string[]]$Levels = @('ice', 'harbor', 'village'),
    [string]$Tag = 'phase2_prof_20261227',
    [int]$SampleSec = 18,
    [int]$Hz = 200,
    [switch]$SkipClean
)
$ErrorActionPreference = 'Stop'
$Levels = @($Levels | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
. "$PSScriptRoot\run_game.ps1"

$g = 'D:\Games\Crysis'
$ini = "$g\CryMT\CryMT.ini"
$origBytes = [IO.File]::ReadAllBytes($ini)
$origHash = (Get-FileHash $ini -Algorithm SHA256).Hash
$outRoot = "$PSScriptRoot\..\..\logs\$Tag"
New-Item -ItemType Directory -Force $outRoot | Out-Null

$levelCfg = @{
    ice     = @{ Cfg = 'crymt_q_cpu';      Log = 'benchmark_cpu.log'; SampleDelay = 12 }
    harbor  = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log';      SampleDelay = 18 }
    village = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log';      SampleDelay = 18 }
}

try {
    & "$PSScriptRoot\ini_env.ps1" -Key CRYMT_FPSLIMIT -Value 0 -Ini $ini

    foreach ($lvl in $Levels) {
        $def = $levelCfg[$lvl]
        $cleanDir = "$outRoot\${lvl}_clean"
        $profDir = "$outRoot\${lvl}_prof"
        New-Item -ItemType Directory -Force $cleanDir, $profDir | Out-Null
        $mt = "$g\CryMT\logs\mt"

        # 1. Clean run without sampler for accurate frame/phase timings.
        if (-not $SkipClean) {
            Remove-Item "$mt\crymt_frames.txt", "$mt\crymt_detail.txt" -ErrorAction SilentlyContinue
            $rc = Invoke-GameRun -Mode dlaa -Gi 0 -Map $lvl -Commands '' -Out $cleanDir `
                -Env @{ CRYMT_FRAMELOG = '1' } -GameArgs "+exec $($def.Cfg)" -Width 2560 -Height 1440 -Limit 300 -NormalPriority
            Write-Output ("[{0,-8} clean] exit={1} {2}s hang={3} crash={4} prob='{5}'" -f $lvl, $rc.ExitCode, $rc.Seconds, $rc.Hang, $rc.Crash, $rc.Problem)
        }

        # 2. Sampled run (CrySampler2 attaches on hidden desktop once the demo runs).
        Remove-Item "$mt\crymt_frames.txt", "$mt\crymt_detail.txt" -ErrorAction SilentlyContinue
        $samplePrefix = "$profDir\s"
        $job = Start-Job -ScriptBlock {
            param($scriptDir, $lvl2, $cfg2, $out2)
            . "$scriptDir\run_game.ps1"
            Invoke-GameRun -Mode dlaa -Gi 0 -Map $lvl2 -Commands '' -Out $out2 `
                -Env @{ CRYMT_FRAMELOG = '1' } -GameArgs "+exec $cfg2" -Width 2560 -Height 1440 -Limit 300 -NormalPriority
        } -ArgumentList $PSScriptRoot, $lvl, $def.Cfg, $profDir

        $t0 = Get-Date
        $p = $null
        while (-not $p -and ((Get-Date) - $t0).TotalSeconds -lt 90) {
            Start-Sleep -Milliseconds 500
            $p = Get-Process Crysis -ErrorAction SilentlyContinue | Select-Object -First 1
        }
        if (-not $p) {
            Receive-Job $job -Wait | Out-Null
            Remove-Job $job
            throw "[$lvl prof] Crysis did not start"
        }
        Start-Sleep -Seconds 5
        $loaded = $false
        while (-not $p.HasExited -and -not $loaded -and ((Get-Date) - $t0).TotalSeconds -lt 150) {
            Start-Sleep -Seconds 1
            $loaded = Select-String -Path "$g\Game.log" -SimpleMatch 'LOADING: Level' -Quiet -ErrorAction SilentlyContinue
        }
        Start-Sleep -Seconds ($def.SampleDelay + 6)
        if (-not $p.HasExited) {
            & "$PSScriptRoot\CrySampler2.exe" $p.Id $SampleSec $Hz $samplePrefix 6 | Out-Host
        }
        $rp = Receive-Job $job -Wait
        Remove-Job $job
        Write-Output ("[{0,-8} prof ] exit={1} {2}s hang={3} crash={4} prob='{5}'" -f $lvl, $rp.ExitCode, $rp.Seconds, $rp.Hang, $rp.Crash, $rp.Problem)
        if (Test-Path "$samplePrefix.threads.txt") {
            Write-Output "  threads:"
            Get-Content "$samplePrefix.threads.txt" | ForEach-Object { Write-Output "    $_" }
        }
        if (Test-Path "$profDir\crymt_stats.txt") {
            $m = Select-String -Path "$profDir\crymt_stats.txt" -Pattern '^corePin:' | Select-Object -First 1
            if ($m) { Write-Output "  $($m.Line)" }
        }
    }
} finally {
    [IO.File]::WriteAllBytes($ini, $origBytes)
    $restoredHash = (Get-FileHash $ini -Algorithm SHA256).Hash
    if ($restoredHash -ne $origHash) { throw "CryMT.ini restore hash mismatch! orig=$origHash restored=$restoredHash" }
    Write-Output "CryMT.ini restored byte-for-byte (SHA256=$restoredHash)"
}

# Phase 1 verification:
#  1) Single-process interleaved A/B/C (crymt_gictl corepin 0 -> 1 -> 2 x 4 rounds, 10 s segments) on island, village, harbor
#  2) Level transition verify (island -> village in one process, CRYMT_PARTICLE_VERIFY=1)
#  3) Crysis Wars smoke + self-tests (Steelmill, CRYMT_PARTICLE_VERIFY=1)
# Preserves D:\Games\Crysis\CryMT\CryMT.ini byte-for-byte (temporarily CRYMT_FPSLIMIT=0).
param([int]$Rounds = 4, [int]$Seconds = 10, [string]$Tag = 'p1_corepin')
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\run_game.ps1"

$g = 'D:\Games\Crysis'
$ini = "$g\CryMT\CryMT.ini"
$origBytes = [IO.File]::ReadAllBytes($ini)
$origHash = (Get-FileHash $ini -Algorithm SHA256).Hash
$dll = "$PSScriptRoot\..\..\build\CryMT.dll"

try {
    & "$PSScriptRoot\ini_env.ps1" -Key CRYMT_FPSLIMIT -Value 0 -Ini $ini

    Write-Output "=== INTERLEAVED A/B/C: corepin 0 vs 1 vs 2 (4 rounds, 10 s) ==="
    foreach ($cfg in @(
        @{ Map = 'island';  Place = '1482 2700 105.2 -7 40'; NoTp = $false },
        @{ Map = 'village'; Place = '1242 1557 106 0 27';    NoTp = $false },
        @{ Map = 'harbor';  Place = '';                      NoTp = $true  }
    )) {
        $t = "${Tag}_$($cfg.Map)"
        Write-Output "--- $t ---"
        $a = @{
            Tag = $t
            Variants = @('cp0=corepin 0', 'cp1=corepin 1', 'cp2=corepin 2')
            Rounds = $Rounds
            Seconds = $Seconds
            Dll = ''
            Map = $cfg.Map
            Mode = 'dlaa'
            Gi = '0'
            GameArgs = ''
            Time = '12'
            NormalPriority = $true
        }
        if ($cfg.NoTp) { $a['NoTeleport'] = $true } else { $a['Place'] = $cfg.Place }
        & "$PSScriptRoot\ab_run.ps1" @a | Out-String -Width 900
        $st = "D:\Games\Crysis-RE\logs\ab_20261127\$t\crymt_stats.txt"
        if (Test-Path $st) {
            Select-String -Path $st -Pattern '^(corePin:|particleMerge:|core pin topology self-test:|particle merge patch:)' | ForEach-Object { "  " + $_.Line }
        }
    }

    Write-Output "=== LEVEL TRANSITION VERIFY (island -> village, CRYMT_PARTICLE_VERIFY=1) ==="
    $outLvl = "$PSScriptRoot\..\..\logs\${Tag}_lvlswitch"
    New-Item -ItemType Directory -Force $outLvl | Out-Null
    $r1 = Invoke-GameRun -Mode dlaa -Gi 0 -Map island `
        -Commands 'crymt_waitlevel;crymt_wait 4;map village;crymt_waitlevel;crymt_wait 4;quit' `
        -Out $outLvl -Env @{ CRYMT_PARTICLE_VERIFY = '1' } -Limit 240 -NormalPriority
    Write-Output ("lvlswitch: exit={0} {1}s hang={2} crash={3} prob='{4}'" -f $r1.ExitCode, $r1.Seconds, $r1.Hang, $r1.Crash, $r1.Problem)
    if (Test-Path "$outLvl\crymt_stats.txt") {
        Select-String -Path "$outLvl\crymt_stats.txt" -Pattern '^(corePin:|particleMerge:|core pin topology self-test:|particle merge patch:)' | ForEach-Object { "  " + $_.Line }
    }

    Write-Output "=== CRYSIS WARS VERIFY + SELF-TESTS (Steelmill) ==="
    $outW = "$PSScriptRoot\..\..\logs\${Tag}_wars"
    New-Item -ItemType Directory -Force $outW | Out-Null
    $r2 = Invoke-GameRun -Wars -Mode dlaa -Gi 0 -Map 'multiplayer/IA/Steelmill' `
        -Commands 'crymt_waitlevel;crymt_wait 6;quit' `
        -Out $outW -Env @{ CRYMT_PARTICLE_VERIFY = '1' } -Limit 180 -NormalPriority
    Write-Output ("wars: exit={0} {1}s hang={2} crash={3} prob='{4}'" -f $r2.ExitCode, $r2.Seconds, $r2.Hang, $r2.Crash, $r2.Problem)
    if (Test-Path "$outW\crymt_stats.txt") {
        Select-String -Path "$outW\crymt_stats.txt" -Pattern '^(corePin:|particleMerge:|core pin topology self-test:|particle merge patch:)' | ForEach-Object { "  " + $_.Line }
    }
} finally {
    [IO.File]::WriteAllBytes($ini, $origBytes)
    $restoredHash = (Get-FileHash $ini -Algorithm SHA256).Hash
    if ($restoredHash -ne $origHash) { throw "CryMT.ini restore hash mismatch! orig=$origHash restored=$restoredHash" }
    Write-Output "CryMT.ini restored byte-for-byte (SHA256=$restoredHash)"
}

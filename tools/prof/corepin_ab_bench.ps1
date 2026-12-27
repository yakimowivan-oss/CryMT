# A/B benchmark for CRYMT_COREPIN=off vs auto on timedemo levels (island, village, harbor, ice).
# Preserves D:\Games\Crysis\CryMT\CryMT.ini byte-for-byte, temporarily setting CRYMT_FPSLIMIT=0.
#   powershell -ExecutionPolicy Bypass -File tools\prof\corepin_ab_bench.ps1 [-Levels island,village,harbor,ice] [-Tag corepin_ab]
param(
    [string[]]$Levels = @('island', 'village', 'harbor', 'ice'),
    [string[]]$Variants = @('off', 'auto'),
    [string]$Tag = 'corepin_ab_20261227',
    [int]$Width = 2560,
    [int]$Height = 1440,
    [int]$Limit = 360
)
$ErrorActionPreference = 'Stop'
$Levels = @($Levels | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Variants = @($Variants | ForEach-Object { $_ -split ',' } | Where-Object { $_ })

. "$PSScriptRoot\run_game.ps1"

$g = 'D:\Games\Crysis'
$ini = "$g\CryMT\CryMT.ini"
$origBytes = [IO.File]::ReadAllBytes($ini)
$origHash = (Get-FileHash $ini -Algorithm SHA256).Hash
$outRoot = "$PSScriptRoot\..\..\logs\$Tag"
New-Item -ItemType Directory -Force $outRoot | Out-Null

$levelCfg = @{
    island  = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log' }
    village = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log' }
    harbor  = @{ Cfg = 'crymt_q_autotest'; Log = 'autotest.log' }
    ice     = @{ Cfg = 'crymt_q_cpu';      Log = 'benchmark_cpu.log' }
}

try {
    & "$PSScriptRoot\ini_env.ps1" -Key CRYMT_FPSLIMIT -Value 0 -Ini $ini
    foreach ($lvl in $Levels) {
        $def = $levelCfg[$lvl]
        if (-not $def) { throw "Unknown level '$lvl'" }
        $demoLog = "$g\Game\Levels\$lvl\$($def.Log)"
        foreach ($v in $Variants) {
            $outDir = "$outRoot\${lvl}_${v}"
            New-Item -ItemType Directory -Force $outDir | Out-Null
            $before = if (Test-Path $demoLog) { (Get-Content $demoLog).Count } else { 0 }
            $mtLogs = "$g\CryMT\logs\mt"
            Remove-Item "$mtLogs\crymt_frames.txt", "$mtLogs\crymt_detail.txt" -ErrorAction SilentlyContinue
            $envMap = @{ CRYMT_COREPIN = $v; CRYMT_FRAMELOG = '1' }
            $r = Invoke-GameRun -Mode dlaa -Gi 0 -Map $lvl -Commands '' -Out $outDir -Env $envMap `
                -GameArgs "+exec $($def.Cfg)" -Width $Width -Height $Height -Limit $Limit -NormalPriority
            $newLines = @(Get-Content $demoLog -ErrorAction SilentlyContinue | Select-Object -Skip $before)
            if ($newLines.Count -gt 0) {
                [IO.File]::WriteAllText("$outDir\bench.log", ($newLines -join "`r`n") + "`r`n", (New-Object System.Text.UTF8Encoding($false)))
            }
            $pinLine = ''
            if (Test-Path "$outDir\crymt_stats.txt") {
                $m = Select-String -Path "$outDir\crymt_stats.txt" -Pattern '^corePin:' | Select-Object -First 1
                if ($m) { $pinLine = $m.Line }
            }
            Write-Output ("[{0,-8} {1,-4}] exit={2} {3}s hang={4} crash={5} prob='{6}'" -f $lvl, $v, $r.ExitCode, $r.Seconds, $r.Hang, $r.Crash, $r.Problem)
            if ($pinLine) { Write-Output "  $pinLine" }
        }
    }
} finally {
    [IO.File]::WriteAllBytes($ini, $origBytes)
    $restoredHash = (Get-FileHash $ini -Algorithm SHA256).Hash
    if ($restoredHash -ne $origHash) { throw "CryMT.ini restore hash mismatch! orig=$origHash restored=$restoredHash" }
    Write-Output "CryMT.ini restored byte-for-byte (SHA256=$restoredHash)"
}

python "$PSScriptRoot\bench_compare.py" $outRoot $Variants[0] $Variants[1] @Levels

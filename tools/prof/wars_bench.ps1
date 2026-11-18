# Crysis Wars 6729: the multiplayer maps' autotest demos (2 passes, the second counts) for each preset through the
# dbghelp loader, like preset_bench.ps1 for Crysis. Writes JSON lines and a table.
#   powershell -File tools\prof\wars_bench.ps1 [-Presets 'vanilla,mt,dx12,dlaa'] [-Maps 'Mesa,Steelmill'] [-Width 2560 -Height 1440]
param([string[]]$Presets = @('vanilla', 'mt', 'dx12', 'dlaa'), [string[]]$Maps = @(), [int]$Width = 2560, [int]$Height = 1440,
      [string]$Out = "$PSScriptRoot\..\..\logs\wars_bench.jsonl", [int]$MaxSec = 400, [int]$SampleAt = 45)
$Presets = @($Presets | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Maps = @($Maps | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$w = 'D:\Games\Crysis Wars'
$all = [ordered]@{Armada = 'IA'; Outpost = 'IA'; Quarry = 'IA'; Steelmill = 'IA'; Beach = 'PS'; Mesa = 'PS'; Plantation = 'PS'; Refinery = 'PS';
                  Shore = 'PS'; Tarmac = 'PS'}
if (-not $Maps.Count) { $Maps = @($all.Keys) }
$presetArgs = @{vanilla = '-crymt=off'; mt = '-crymt=mt'; dx12 = '-crymt=dx12 -crymt-gi=0'; dlaa = '-crymt=dlaa -crymt-gi=0'}
if (-not (Test-Path "$w\Bin64\dbghelp.dll")) { throw 'no Bin64\dbghelp.dll in the Wars folder (the CryMT loader)' }
if (-not (Test-Path "$w\Game\Config\crymt_q_autotest.cfg")) { Copy-Item 'D:\Games\Crysis\Game\Config\crymt_q_autotest.cfg' "$w\Game\Config\" }
New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
$mtLogs = "$w\CryMT\logs\mt"
foreach ($map in $Maps) {
    $kind = $all[$map]
    $rules = if ($kind -eq 'IA') { 'InstantAction' } else { 'PowerStruggle' }
    $log = "$w\Game\Levels\Multiplayer\$kind\$map\autotest.log"
    foreach ($p in $Presets) {
        $before = if (Test-Path $log) { (Get-Content $log).Count } else { 0 }
        $fault = "$mtLogs\crymt_fault.txt"
        $fb = if (Test-Path $fault) { (Get-Item $fault).Length } else { 0 }
        $t0 = Get-Date
        $gameArgs = "-dx10 -devmode $($presetArgs[$p]) +r_Width $Width +r_Height $Height +r_Fullscreen 0 +sv_gamerules $rules +map multiplayer/$kind/$map s +exec crymt_q_autotest"
        $proc = Start-Process "$w\Bin64\Crysis.exe" -ArgumentList $gameArgs -WorkingDirectory "$w\Bin64" -PassThru
        $cpuPerf = $null; $bg = ''
        if (-not $proc.WaitForExit($SampleAt * 1000)) {
            try {
                $cpuPerf = (Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation -Filter "Name='_Total'").PercentProcessorPerformance
                $bg = (@(Get-CimInstance Win32_PerfFormattedData_PerfProc_Process | Where-Object { $_.Name -notmatch '^(_Total|Idle|Crysis.*|WmiPrvSE.*)$' -and $_.PercentProcessorTime -gt 10 } |
                       Sort-Object PercentProcessorTime -Descending | Select-Object -First 3 | ForEach-Object { "$($_.Name)=$($_.PercentProcessorTime)" }) -join ' ')
            } catch { $bg = 'sample failed' }
        }
        $done = $proc.WaitForExit([Math]::Max(1, $MaxSec - [int]((Get-Date) - $t0).TotalSeconds) * 1000)
        if (-not $done) { Stop-Process -Id $proc.Id -Force }
        Start-Sleep -Seconds 3
        Get-Process CryMTReport -ErrorAction SilentlyContinue | Stop-Process -Force
        $stats = Get-Item "$mtLogs\crymt_stats.txt" -ErrorAction SilentlyContinue
        $ran = $p -eq 'vanilla' -or ($stats -and $stats.LastWriteTime -ge $t0)
        $new = @(Get-Content $log -ErrorAction SilentlyContinue | Select-Object -Skip $before)
        $avgs = @($new | Select-String 'Average FPS:\s*([\d.]+)' | ForEach-Object { [double]$_.Matches[0].Groups[1].Value })
        $fa = if (Test-Path $fault) { (Get-Item $fault).Length } else { 0 }
        $ok = $done -and $proc.ExitCode -eq 0 -and $avgs.Count -ge 2 -and $ran
        $rec = [ordered]@{map = $map; preset = $p; ok = $ok; exit = $(if ($done) { $proc.ExitCode } else { 'timeout' }); fault = ($fa -ne $fb); crymtRan = $ran
                          sec = [int]((Get-Date) - $t0).TotalSeconds; avg = $(if ($avgs.Count -ge 2) { $avgs[1] } else { $null })
                          pass1 = $(if ($avgs.Count -ge 1) { $avgs[0] } else { $null }); width = $Width; height = $Height; time = (Get-Date -Format s); cpuPerf = $cpuPerf; bg = $bg}
        ($rec | ConvertTo-Json -Compress) | Add-Content $Out
        "{0,-11} {1,-8} ok={2,-5} avg={3,-7} pass1={4,-7} {5} s fault={6} cpu={7}% {8}" -f $map, $p, $ok, $rec.avg, $rec.pass1, $rec.sec, $rec.fault, $cpuPerf, $bg
    }
}

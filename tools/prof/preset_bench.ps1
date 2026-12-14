# The launcher's preset numbers: every preset on the chosen tests, through the dbghelp loader like a player's start
# (-crymt=<mode>, -crymt-gi=0|1; CryMT.ini is not changed), 2 passes per run, the second counts (the first loads
# textures and compiles shaders). Writes JSON lines and a table.
#   powershell -File tools\prof\preset_bench.ps1 [-Width 2560 -Height 1440] [-Out <file.jsonl>] [-Split <tag>]
# -Split <tag>: CryMT's per-frame split (CRYMT_FRAMELOG=1) for every CryMT preset, copied to logs\bench\<tag>\
# <test>_<preset>.frames/.detail/.stats.txt (tools\prof\bench_split.py reads them). Extra preset dlaa_cb = MT + DLAA with
# the coverage buffer on (e_cbuffer 1 as a test command, after the ini's [CVars] e_cbuffer=0): its cost.
# The ini's [Env] overrides env vars: take CRYMT_FPSLIMIT out of CryMT.ini first (tools\prof\ini_env.ps1).
param([int]$Width = 2560, [int]$Height = 1440, [string]$Out = "$PSScriptRoot\..\..\logs\preset_bench.jsonl", [int]$MaxSec = 600,
      [string[]]$Tests = @('cpu2', 'gpu', 'village', 'harbor'), [string[]]$Presets = @('vanilla', 'mt', 'dx12', 'dlaa', 'full'),
      [string]$Split = '', [int]$SampleAt = 45)
# powershell -File passes a list as one string: split it again.
$Tests = @($Tests | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Presets = @($Presets | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$g = 'D:\Games\Crysis'
if (-not (Test-Path "$g\Bin64\dbghelp.dll")) { throw 'no Bin64\dbghelp.dll (the CryMT loader): every preset would run vanilla' }
$iniText = [IO.File]::ReadAllText("$g\CryMT\CryMT.ini")
if ($iniText -match '(?m)^CRYMT_FPSLIMIT=\s*[^\s;]') { throw 'CryMT.ini has CRYMT_FPSLIMIT: take it out for the bench (tools\prof\ini_env.ps1)' }
$splitDir = if ($Split) { "$PSScriptRoot\..\..\logs\bench\$Split" } else { '' }
if ($splitDir) { New-Item -ItemType Directory -Force $splitDir | Out-Null }
$testDefs = @{
    cpu2 = @{Level = 'ice'; Cfg = 'crymt_q_cpu'; Log = 'benchmark_cpu.log'}
    cpu = @{Level = 'island'; Cfg = 'crymt_q_cpu'; Log = 'benchmark_cpu.log'}
    gpu = @{Level = 'island'; Cfg = 'crymt_q_gpu'; Log = 'benchmark_gpu.log'}
    village = @{Level = 'village'; Cfg = 'crymt_q_autotest'; Log = 'autotest.log'}
    island = @{Level = 'island'; Cfg = 'crymt_q_autotest'; Log = 'autotest.log'}
    harbor = @{Level = 'harbor'; Cfg = 'crymt_q_autotest'; Log = 'autotest.log'}
}
$presetArgs = [ordered]@{vanilla = '-crymt=off'; mt = '-crymt=mt'; dx12 = '-crymt=dx12 -crymt-gi=0'; dlaa = '-crymt=dlaa -crymt-gi=0'; full = '-crymt=dlaa -crymt-gi=1'
                         dlaa_cb = '-crymt=dlaa -crymt-gi=0'}
$presetCmd = @{dlaa_cb = 'e_cbuffer 1'}
New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
foreach ($t in $Tests) {
    $test = $testDefs[$t]
    foreach ($p in $Presets) {
        $log = "$g\Game\Levels\$($test.Level)\$($test.Log)"
        $before = if (Test-Path $log) { (Get-Content $log).Count } else { 0 }
        $fault = "$g\CryMT\logs\mt\crymt_fault.txt"
        $fb = if (Test-Path $fault) { (Get-Item $fault).Length } else { 0 }
        $t0 = Get-Date
        $gameArgs = "-dx10 -DEVMODE $($presetArgs[$p]) +r_Width $Width +r_Height $Height +r_Fullscreen 0 +map $($test.Level) +exec $($test.Cfg)"
        $mtLogs = "$g\CryMT\logs\mt"
        if ($splitDir) { Remove-Item "$mtLogs\crymt_frames.txt", "$mtLogs\crymt_detail.txt" -ErrorAction SilentlyContinue; $env:CRYMT_FRAMELOG = '1' }
        if ($p -eq 'dx12') { $env:CRYMT_AA = 'off' }
        if ($presetCmd[$p]) { $env:CRYMT_TESTCMD = $presetCmd[$p]; $env:CRYMT_TESTCMDSEC = '1' }
        $proc = Start-Process "$g\Bin64\Crysis.exe" -ArgumentList $gameArgs -WorkingDirectory "$g\Bin64" -PassThru
        Remove-Item Env:CRYMT_FRAMELOG, Env:CRYMT_AA, Env:CRYMT_TESTCMD, Env:CRYMT_TESTCMDSEC -ErrorAction SilentlyContinue
        # 2026-11-18: some runs had every CPU phase ~1.45x slower with the same work and GPU (the PC, not the build): one
        # sample in the run of the CPU clock (% of base) and of other processes' CPU (% of one core, top 3 over 10 %).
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
        # 2026-11-18: the loader was gone and five "presets" ran vanilla unnoticed: CryMT writes crymt_stats.txt at quit.
        $stats = Get-Item "$g\CryMT\logs\mt\crymt_stats.txt" -ErrorAction SilentlyContinue
        if ($p -ne 'vanilla' -and (-not $stats -or $stats.LastWriteTime -lt $t0)) { throw "$t $p`: CryMT did not run (crymt_stats.txt not written)" }
        if ($splitDir -and $p -ne 'vanilla') {
            foreach ($f in 'frames', 'detail', 'stats') { Copy-Item "$mtLogs\crymt_$f.txt" "$splitDir\$($t)_$p.$f.txt" -Force -ErrorAction SilentlyContinue }
            $census = Get-Item "$mtLogs\d3d10_census.txt" -ErrorAction SilentlyContinue  # D3D12 modes only (else stale)
            if ($census -and $census.LastWriteTime -ge $t0) { Copy-Item $census.FullName "$splitDir\$($t)_$p.census.txt" -Force }
        }
        # The log has "Play Time: .., Average FPS: x" and then "Min FPS: y at frame .." for every pass.
        $new = @(Get-Content $log -ErrorAction SilentlyContinue | Select-Object -Skip $before)
        $avgs = @($new | Select-String 'Average FPS:\s*([\d.]+)' | ForEach-Object { [double]$_.Matches[0].Groups[1].Value })
        $mins = @($new | Select-String 'Min FPS:\s*([\d.]+)' | ForEach-Object { [double]$_.Matches[0].Groups[1].Value })
        $passes = @(for ($k = 0; $k -lt [Math]::Min($avgs.Count, $mins.Count); $k++) { @{avg = $avgs[$k]; min = $mins[$k]} })
        $fa = if (Test-Path $fault) { (Get-Item $fault).Length } else { 0 }
        $ok = $done -and $proc.ExitCode -eq 0 -and $passes.Count -ge 2
        $rec = [ordered]@{test = $t; preset = $p; ok = $ok; exit = $(if ($done) { $proc.ExitCode } else { 'timeout' }); fault = ($fa -ne $fb); sec = [int]((Get-Date) - $t0).TotalSeconds
                          avg = $(if ($passes.Count -ge 2) { $passes[1].avg } else { $null }); min = $(if ($passes.Count -ge 2) { $passes[1].min } else { $null })
                          pass1 = $(if ($passes.Count -ge 1) { $passes[0].avg } else { $null }); width = $Width; height = $Height; time = (Get-Date -Format s)
                          cpuPerf = $cpuPerf; bg = $bg}
        ($rec | ConvertTo-Json -Compress) | Add-Content $Out
        "{0,-8} {1,-8} ok={2,-5} avg={3,-7} min={4,-7} pass1={5,-7} {6} s  cpu={7}% {8}" -f $t, $p, $ok, $rec.avg, $rec.min, $rec.pass1, $rec.sec, $cpuPerf, $bg
    }
}

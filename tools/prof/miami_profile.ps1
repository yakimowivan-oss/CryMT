# Thread profile of the installed build (or -Dll) at the user's miami view (Full, 18:00), hidden: ab_run.ps1 runs one
# segment of -Seconds; once the level is loaded and the view settled, CrySampler2 samples -SampleSec at -Hz.
#   powershell -File tools\prof\miami_profile.ps1 -Tag shadows1 [-Variant 'base=@e_cbuffer 1'] [-Env 'K=V'] [-Exact]
# Then: python tools\prof\rtfuncs.py logs\ab_20261127\<tag>\s <render thread index>   (index from s.threads.txt)
param([string]$Tag = 'prof', [string]$Variant = 'base=@e_cbuffer 1', [int]$Seconds = 45, [int]$SampleSec = 15, [int]$Hz = 200,
      [string]$Env = '', [string]$Dll = '', [switch]$Exact)
$out = "D:\Games\Crysis-RE\logs\ab_20261127\$Tag"
New-Item -ItemType Directory -Force $out | Out-Null
$log = 'D:\Games\Crysis\Game.log'
$job = Start-Job -ScriptBlock {
    param($t, $v, $s, $e, $d)
    & 'D:\Games\Crysis-RE\tools\prof\ab_run.ps1' -Tag $t -Variants $v -Rounds 1 -Seconds $s -Env $e -Dll $d
} -ArgumentList $Tag, $Variant, $Seconds, $Env, $Dll
$t0 = Get-Date
$p = $null
while (-not $p -and ((Get-Date) - $t0).TotalSeconds -lt 120) { Start-Sleep -Milliseconds 500; $p = Get-Process Crysis -ErrorAction SilentlyContinue | Select-Object -First 1 }
if (-not $p) { Receive-Job $job -Wait; throw 'the game did not start' }
Start-Sleep -Seconds 5 # Game.log still holds the last run's "loading time" until the new process rewrites it
$loaded = $false
while (-not $p.HasExited -and -not $loaded -and ((Get-Date) - $t0).TotalSeconds -lt 300) {
    Start-Sleep -Seconds 1
    $loaded = Select-String -Path $log -SimpleMatch 'loading time' -Quiet -ErrorAction SilentlyContinue
}
# crymt_waitlevel (100 3D scenes), teleport 2 s, wait 10 s, settle 3 s: the segment runs from ~16 s after the load
Start-Sleep -Seconds 22
if (-not $p.HasExited) {
    $args2 = @($p.Id, $SampleSec, $Hz, "$out\s", 6)
    if ($Exact) { $args2 += 'exact' }
    & 'D:\Games\Crysis-RE\tools\prof\CrySampler2.exe' @args2 | Out-Null
}
Receive-Job $job -Wait
Remove-Job $job
if (Test-Path "$out\s.threads.txt") { Get-Content "$out\s.threads.txt" }

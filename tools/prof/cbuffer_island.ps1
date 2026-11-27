# The old far-relief flicker check (NOTES "Far relief / undergrowth flicker", 2026-11-05) on the installed build, hidden:
# the gitest timedemo on island (2207 frames), windows of 50 consecutive frames from world frames 2040 and 2110 (a window is written only once
# all its frames are in: the demo must not end first) at 1920x1080, A-B-A flicker pixels in the
# mountain area (flickaba.py threshold 10, region 0,80,960,420). 2026-11-05 with the race: 3-7 patches (~1-2k px) per 100
# frames with the coverage buffer on, 0 with e_cbuffer 0.
#   powershell -File tools\prof\cbuffer_island.ps1 -Variants cb1,cb0,cb1,cb0 [-Dll <CryMT.dll>]
param([string]$Variants = 'cb1,cb0', [int]$Count = 50, [string]$Frames = '2040,2110', [string]$Dll = '')
. "$PSScriptRoot\run_game.ps1"
$play = 'D:\Games\Crysis\CryMT\logs\play' # where the D3D12 back end writes captures (CryMTCapture)
$outRoot = 'D:\Games\Crysis-RE\logs\cbuffer_island'
New-Item -ItemType Directory -Force $outRoot | Out-Null
$i = 0
foreach ($v in ($Variants -split ',')) {
    $i++
    $tag = "cbi_${v}_$i"
    Remove-Item "$play\${tag}_*.ppm" -ErrorAction SilentlyContinue
    $cv = if ($v -eq 'cb0') { '+e_cbuffer 0' } else { '' }
    $env1 = @{CRYMT_CAPTURE_FRAME = $Frames; CRYMT_CAPTURE_COUNT = "$Count"; CRYMT_CAPTURE_TAG = $tag}
    $r = Invoke-GameRun -Mode dlaa -Gi 1 -Map island -Commands 'crymt_wait 400' -Out "$outRoot\$tag" -Env $env1 -Dll $Dll `
        -Width 1920 -Height 1080 -Limit 300 -GameArgs "$cv +r_MotionBlur 0 +exec giplay"
    $cb = Select-String -Path "$outRoot\$tag\Game.log" -SimpleMatch 'e_cbuffer = ' -ErrorAction SilentlyContinue | Select-Object -First 1
    "$tag  exit=$($r.ExitCode) $($r.Seconds)s problem='$($r.Problem)'  $(if ($cb) { ($cb.Line -replace '\$\d', '').Trim() } else { 'e_cbuffer: engine default' })"
    foreach ($w in 1..(($Frames -split ',').Count)) {
        $files = @((Get-ChildItem "$play\${tag}_w${w}_*.ppm" -ErrorAction SilentlyContinue | Sort-Object { [int]($_.BaseName -replace '.*_c', '') }).FullName)
        if ($files.Count -lt 3) { "  window $w : $($files.Count) frames"; continue }
        $o = python D:\Games\Crysis-RE\tools\prof\flickaba.py "$outRoot\${tag}_w$w.png" @files threshold=10 region=0,80,960,420
        $counts = @((($o | Select-Object -First 1) -replace '^[^:]*:\s*', '') -split ' ' | Where-Object { $_ -ne '' } | ForEach-Object { [int]$_ })
        "  window $w : $($files.Count) frames, frames with a one-frame patch (>300 px): $(@($counts | Where-Object { $_ -gt 300 }).Count), most $(($counts | Measure-Object -Maximum).Maximum) px, all: $($counts -join ' ')"
    }
    Remove-Item "$play\${tag}_*.ppm" -ErrorAction SilentlyContinue
}

# The user's bug spots (memory user-bug-list): hidden runs (run_game.ps1), one per variant of environment variables; per spot a
# full-size capture (crymt_capture 1) and a stream of the presented frames (1/8 size) for its seconds. CamPos x y z, Angl pitch yaw
# as the overlay shows them, then the stream's seconds and (optional) the time of day.
#   powershell -File tools\prof\user_bugs.ps1 -Tag beach1 -Map 'multiplayer/PS/Beach s' -GameArgs '+sv_gamerules InstantAction'
#       -Spots 'hor 1508 2207 196 0 153 3|oce 1508 2206 196 -4 -78 25' -Variants 'ssr=|planar=CRYMT_WATERCUBE:0'
# -Dumps: which dumps of the captures to keep beside the pictures, a regular expression ('all': every one, 0.4 GB a capture; '_gi\.f16|_mv00_in').
# -Pak: a shader pak of make_pak.ps1 for the run. A variant: name=VAR:value,VAR:value. Results: logs\userbugs\<tag>\<variant>\ (stream.raw, spot_<name>.ppm, the logs).
param([string]$Tag = 'b1', [string]$Map = 'village', [string]$GameArgs = '', [string]$Spots = '', [string]$Variants = 'base=', [string]$Pre = '', [string]$Live = '',
      [double]$Settle = 8, [int]$Limit = 260, [string]$Mode = 'dlaa', [string]$Gi = '1', [string]$Dll = '', [int]$Width = 2560, [int]$Height = 1440, [string]$Pak = '', [string]$Dumps = '')
. "$PSScriptRoot\run_game.ps1"
$play = 'D:\Games\Crysis\CryMT\logs\play'
foreach ($variant in $Variants -split '\|') {
    $name, $vars = $variant -split '=', 2
    $o = "D:\Games\Crysis-RE\logs\userbugs\$Tag\$name"
    Remove-Item $o -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $o | Out-Null
    $e = @{CRYMT_CAPTURE_TAG = 'userbug'; CRYMT_CAPTURE_STREAM = '8'}
    foreach ($v in ($vars -split ',' | Where-Object { $_ })) { $k, $x = $v -split ':', 2; $e[$k] = $x }
    $c = "crymt_gictl stream 0;crymt_waitlevel;crymt_wait 2;crymt_gictl panel 0;r_DisplayInfo 0;cl_hud 0;g_godMode 1;ai_IgnorePlayer 1;c_shakeMult 0;r_MotionBlur 0;#g_localActor:EnablePhysics(false);crymt_wait 1"
    if ($Pre) { $c += ";$Pre" }
    $names = @()
    foreach ($spot in $Spots -split '\|') {
        $v = $spot.Trim() -split '\s+'
        $names += $v[0]
        $pt = [math]::Round([double]$v[4] * [math]::PI / 180, 4); $yw = [math]::Round([double]$v[5] * [math]::PI / 180, 4); $f = [double]$v[3] - 1.2
        $a = "{x=$pt,y=0,z=$yw}"
        if ($v.Count -gt 7) { $c += ";e_time_of_day $($v[7])" }
        $c += ";goto $($v[1]) $($v[2]) $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($v[1]),y=$($v[2]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait $Settle"
        # -Live 'base=|novfog=crymt_gictl vfog 0': variants within the run, each its own stream segment (and capture)
        foreach ($x in $(if ($Live) { $Live -split '\|' } else { '=' })) {
            foreach ($q in (($x -split '=', 2)[1] -split ',' | Where-Object { $_.Trim() })) { $c += ';' + $q.Trim() }
            if ($Live) { $c += ';crymt_wait 1' }
            $c += ";crymt_capture 1;crymt_wait 2;crymt_gictl stream 1;crymt_wait $($v[6]);crymt_gictl stream 0;crymt_wait 0.5"
        }
    }
    $c += ';crymt_wait 1;quit'
    Remove-Item "$play\userbug_stream.raw" -Force -ErrorAction SilentlyContinue # a run before's (it would not count as new, and grow)
    $before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
    $r = Invoke-GameRun -Mode $Mode -Gi $Gi -Map $Map -GameArgs $GameArgs -Commands $c -Out $o -Env $e -Limit $Limit -Dll $Dll -Width $Width -Height $Height -Pak $(if ($Pak) { $Pak } else { $env:CRYMT_TESTPAK })
    "$name exit $($r.ExitCode) $($r.Seconds) s hang $($r.Hang) crash $($r.Crash) $($r.Problem)"
    $new = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name } | Sort-Object LastWriteTime)
    $new | Where-Object { $_.Name -match 'stream\.raw$' } | ForEach-Object { Move-Item $_.FullName "$o\stream.raw" -Force }
    # the plain picture of each capture, in the order of the spots; the capture's other dumps are not needed here
    $pics = @($new | Where-Object { $_.Name -match '^key_.*_(out|c0|w0_c0)\.ppm$' -or $_.Name -match '^key_[0-9_a-z]*\.ppm$' })
    "pictures: $(@($new | Where-Object { $_.Name -match '_w1_c1.ppm$' }).Count)"
    $new | Where-Object { $_.Name -match '^key_' } | ForEach-Object {
        if ($Dumps -eq 'all' -or $_.Name -match '_w\d_c\d\.ppm$|mvinfo\.txt$' -or ($Dumps -and $_.Name -match $Dumps)) { Move-Item $_.FullName "$o\$($_.Name)" -Force }
        else { Remove-Item $_.FullName -Force }
    }
    "spots: $($names -join ' ')"
}

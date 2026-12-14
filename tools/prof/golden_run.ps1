# The reference run: hidden runs of every preset at fixed places, measured and compared with the stored baseline, red or green.
#   powershell -File tools\prof\golden_run.ps1                      every preset once, compared (~6 min)
#   powershell -File tools\prof\golden_run.ps1 -Only full,mt        some
#   powershell -File tools\prof\golden_run.ps1 -Learn 3             the baseline anew from that many runs
#   [-Dll, -WarsDll: the DLLs measured, those of build by default (before an install); '' the installed] [-Env2 @{CRYMT_POISON='all'}] [-Note text]
# Per preset and place: a still view (the luma of 4 x 4 regions, its steps over time, flicker of 8x8 blocks, single-frame flashes) and
# a slow turn (single-frame flashes: shadow dropouts); per run the health counters of the logs (golden_health.json), hangs, crashes,
# the player's files. golden_report.py does the measuring; every run adds a line to logs\golden\history.jsonl. FPS is written, not judged:
# the PC is in use. The user's CryMT.ini applies: a changed one is reported with its name.
param([string]$Only = '', [int]$Learn = 0, [string]$Dll = 'D:/Games/Crysis-RE/build/CryMT.dll', [string]$WarsDll = 'D:/Games/Crysis-RE/build/CryMT_Wars.dll', [hashtable]$Env2 = @{}, [string]$Note = '', [switch]$Keep, [string]$Out = 'D:\Games\Crysis-RE\logs\golden')
. "$PSScriptRoot\run_game.ps1"
Set-Location D:\Games\Crysis-RE
$places = @{ # CamPos x y z, Angl pitch yaw as the overlay shows them
    village1 = '1139 598 122 -4 31'; village2 = '1300 1585 106 -2 -16'; mine1 = '2389 2345 236 -1 -1'; mine2 = '2387 2293 236 -2 -2';
    shore = '1479 2718 101 -10 40'
}
$still = 4; $settle = 7; $turnFrames = 300
function At([string]$name, [bool]$turn, [bool]$d3d10) {
    $p = $places[$name] -split ' '
    $pt = [math]::Round([double]$p[3] * [math]::PI / 180, 4); $yw = [math]::Round([double]$p[4] * [math]::PI / 180, 4); $f = [double]$p[2] - 1.2
    $a = "{x=$pt,y=0,z=$yw}"
    $c = ";goto $($p[0]) $($p[1]) $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($p[0]),y=$($p[1]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait $settle"
    if ($d3d10) { return "$c;crymt_capture 6;crymt_wait 3" }
    $c += ";crymt_gictl stream 1;crymt_wait $still;crymt_gictl stream 0"
    if ($turn) {
        $c += ";crymt_wait 0.5;#crymt_n=0 function crymt_p() g_localActor:SetAngles({x=$pt,y=0,z=$yw+crymt_n*0.002}) crymt_n=crymt_n+1 if crymt_n<$turnFrames then Script.SetTimer(1,crymt_p) end end" +
              ";crymt_gictl stream 1;#crymt_p();crymt_wait 4;crymt_gictl stream 0"
    }
    $c
}
$quiet = 'crymt_gictl panel 0;r_DisplayInfo 0;cl_hud 0;g_godMode 1;ai_IgnorePlayer 1;c_shakeMult 0;e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;e_time_of_day_speed 0;r_MotionBlur 0'
# no soldiers, vehicles or animals: they walk through the still views
$player = '#g_localActor:EnablePhysics(false);#g_localActor.actor:HolsterItem(true);#for k,c in pairs({[[Grunt]],[[Boid]],[[Birds]],[[Fish]],[[Crabs]],[[Chickens]],[[Turtles]],[[Frogs]]}) do for i,e in pairs(System.GetEntitiesByClass(c) or {}) do System.RemoveEntity(e.id) end end;#crymt_i=0 for i,e in pairs(System.GetEntitiesByClass([[ParticleEffect]]) or {}) do if e.Properties and string.find(tostring(e.Properties.ParticleEffect),[[insects]]) then System.RemoveEntity(e.id) crymt_i=crymt_i+1 end end System.LogAlways([[golden: insect effects removed ]]..crymt_i);ai_SystemUpdate 0;crymt_wait 1'
function Level([string]$hour) { "crymt_waitlevel;crymt_wait 2;$quiet;$player;e_time_of_day $hour" }
$wars = @{Wars = $true; Map = 'multiplayer/IA/Steelmill s'; GameArgs = '+sv_gamerules InstantAction'}
$next = ';map mine;crymt_wait 1;'
$nextIsland = ';map island;crymt_wait 1;'
$runs = [ordered]@{
    full     = @{Mode = 'dlaa'; Gi = '1'; Segments = 'village1.still,village1.turn,village2.still,mine1.still,mine1.turn,mine2.still,shore.still'
                 Commands = (Level '9') + (At 'village1' $true $false) + (At 'village2' $false $false) + $next + (Level '12') + (At 'mine1' $true $false) + (At 'mine2' $false $false) + $nextIsland + (Level '9.5') + (At 'shore' $false $false)}
    dlaa     = @{Mode = 'dlaa'; Gi = '0'; Segments = 'village2.still,village2.turn,mine1.still'
                 Commands = 'crymt_gictl aa 4;' + (Level '9') + (At 'village2' $true $false) + $next + (Level '12') + (At 'mine1' $false $false)}
    dx12     = @{Mode = 'dx12'; Gi = '0'; Segments = 'village2.still,village2.turn,mine1.still'
                 Commands = (Level '9') + (At 'village2' $true $false) + $next + (Level '12') + (At 'mine1' $false $false)}
    mt       = @{Mode = 'mt'; Gi = '0'; Segments = 'village2.still,mine1.still'
                 Commands = (Level '9') + (At 'village2' $false $true) + $next + (Level '12') + (At 'mine1' $false $true)}
    warsfull = @{Mode = 'dlaa'; Gi = '1'; Segments = 'spawn.still'; Commands = 'crymt_waitlevel;crymt_wait 8;crymt_gictl panel 0;r_DisplayInfo 0;cl_hud 0;c_shakeMult 0;e_wind 0;crymt_wait 2;crymt_gictl stream 1;crymt_wait 4;crymt_gictl stream 0'} + $wars
    warsmt   = @{Mode = 'mt'; Gi = '0'; Segments = 'spawn.still'; Commands = 'crymt_waitlevel;crymt_wait 8;r_DisplayInfo 0;cl_hud 0;c_shakeMult 0;e_wind 0;crymt_wait 2;crymt_capture 6;crymt_wait 3'} + $wars
}
$commit = (git rev-parse --short HEAD) + $(if (git status --porcelain -- src) { '+' } else { '' })
$rounds = [math]::Max(1, $Learn)
$stamp = Get-Date -Format yyyyMMdd_HHmmss
$t0 = Get-Date
for ($round = 1; $round -le $rounds; $round++) {
    foreach ($n in $runs.Keys) {
        if ($Only -and ($Only -split ',') -notcontains $n) { continue }
        $a = @{}; foreach ($k in $runs[$n].Keys) { if ($k -ne 'Segments') { $a[$k] = $runs[$n][$k] } }
        $d3d10 = $a.Mode -eq 'mt'
        $a.Commands = "crymt_gictl stream 0;$($a.Commands);crymt_wait 1;quit"
        $o = "$Out\$n"
        Remove-Item $o -Recurse -Force -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Force $o | Out-Null
        $play = if ($a.Wars) { 'D:\Games\Crysis Wars\CryMT\logs\play' } else { 'D:\Games\Crysis\CryMT\logs\play' }
        $before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
        $e = @{CRYMT_CAPTURE_TAG = 'golden'}
        if ($n -eq 'dx12') { $e['CRYMT_AA'] = 'off' }
        if ($d3d10) { $e['CRYMT_CAPTURE_D3D10'] = '1' } else { $e['CRYMT_CAPTURE_STREAM'] = '8' }
        foreach ($k in $Env2.Keys) { $e[$k] = $Env2[$k] }
        $d = if ($a.Wars) { $WarsDll } else { $Dll }
        Get-ChildItem $play -File -Filter 'golden*' -ErrorAction SilentlyContinue | Remove-Item -Force # an earlier broken-off run's
        $r = Invoke-GameRun @a -Out $o -Env $e -Dll $d -Limit 320
        Get-ChildItem $play -File -Filter 'golden*' -ErrorAction SilentlyContinue | ForEach-Object { Move-Item $_.FullName "$o\$($_.Name)" -Force }
        $dllUsed = if ($d) { $d } elseif ($a.Wars) { 'D:\Games\Crysis Wars\CryMT\CryMT_Wars.dll' } else { 'D:\Games\Crysis\CryMT\CryMT.dll' }
        $ini = if ($a.Wars) { 'D:\Games\Crysis Wars\CryMT\CryMT.ini' } else { 'D:\Games\Crysis\CryMT\CryMT.ini' }
        $info = [ordered]@{preset = $n; commit = $commit; time = (Get-Date -Format s); segments = $runs[$n].Segments; still = $still; d3d10 = $d3d10
                           problem = $r.Problem; seconds = $r.Seconds; dll = (Get-FileHash $dllUsed -Algorithm MD5).Hash.Substring(0, 8)
                           ini = (Get-FileHash $ini -Algorithm MD5).Hash.Substring(0, 8); env = (@($Env2.Keys | Sort-Object | ForEach-Object { "$_=$($Env2[$_])" }) -join ' '); note = $Note}
        [IO.File]::WriteAllText("$o\run.json", ($info | ConvertTo-Json -Compress))
        python "$PSScriptRoot\golden_report.py" measure $o
        if ($Learn) { Copy-Item "$o\metrics.json" "$Out\learn_${n}_$round.json" -Force }
        if (-not $Keep) { Get-ChildItem $o -File | Where-Object { $_.Extension -in '.raw', '.ppm' } | Remove-Item -Force }
    }
}
if ($Learn) { python "$PSScriptRoot\golden_report.py" learn $Out "$PSScriptRoot\golden_baseline.json" }
else { python "$PSScriptRoot\golden_report.py" judge $Out "$PSScriptRoot\golden_baseline.json" $Only }
$code = $LASTEXITCODE
'{0:N0} s' -f ((Get-Date) - $t0).TotalSeconds
exit $code

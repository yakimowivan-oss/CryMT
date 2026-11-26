# Walks the same path per variant (Lua, a fixed step a frame) with the full-size frame stream on: GTAO's boiling in motion.
param([string]$Tag = 'boil1', [string]$Variants = '', [string]$Map = 'village', [string]$Spot = '1119 753 112 0 -16', [string]$Time = '15',
      [int]$Frames = 160, [double]$Step = 0.03, [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll', [int]$W = 1920, [int]$H = 1080, [string]$Pre = '', [switch]$Ao, [switch]$GiTex, [double]$Turn = 0, [double]$Bob = 0)
. D:\Games\Crysis-RE\tools\prof\run_game.ps1
$play = 'D:\Games\Crysis\CryMT\logs\play'
$o = "D:\Games\Crysis-RE\logs\userbugs\$Tag"
Remove-Item $o -Recurse -Force -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force $o | Out-Null
Remove-Item "$play\boil_stream.raw", "$play\boil_aostream.raw", "$play\boil_gifullstream.raw" -Force -ErrorAction SilentlyContinue
$v = $Spot -split '\s+'
$pt = [math]::Round([double]$v[3] * [math]::PI / 180, 4); $yw = [math]::Round([double]$v[4] * [math]::PI / 180, 4); $f = [double]$v[2] - 1.2
$a = "{x=$pt,y=0,z=$yw}"
$c = "crymt_gictl stream 0;crymt_waitlevel;crymt_wait 2;crymt_gictl panel 0;r_DisplayInfo 0;cl_hud 0;g_godMode 1;ai_IgnorePlayer 1;c_shakeMult 0;r_MotionBlur 0;e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;e_time_of_day_speed 0;crymt_gictl tonemap 0"
$c += ";#g_localActor:EnablePhysics(false);#g_localActor.actor:HolsterItem(true);#for k,c in pairs({[[Grunt]],[[Boid]],[[Birds]],[[Fish]],[[Crabs]],[[Chickens]],[[Turtles]],[[Frogs]]}) do for i,e in pairs(System.GetEntitiesByClass(c) or {}) do System.RemoveEntity(e.id) end end;ai_SystemUpdate 0"
if ($Pre) { $c += ";$Pre" }
$c += ";e_time_of_day $Time;goto $($v[0]) $($v[1]) $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($v[0]),y=$($v[1]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait 6"
$c += ";#local p=g_localActor:GetWorldPos() crymt_x0=p.x crymt_y0=p.y crymt_z0=p.z crymt_dx=-math.sin($yw)*$Step crymt_dy=math.cos($yw)*$Step System.LogAlways([[boil: start ]]..p.x..[[ ]]..p.y..[[ ]]..p.z)"
$c += ";#function crymt_m() g_localActor:SetWorldPos({x=crymt_x0+crymt_n*crymt_dx,y=crymt_y0+crymt_n*crymt_dy,z=crymt_z0}) g_localActor:SetAngles({x=$pt+$([math]::Round($Bob * [math]::PI / 180, 5))*math.sin(crymt_n*0.157),y=0,z=$yw+crymt_n*$([math]::Round($Turn * [math]::PI / 180, 6))}) crymt_n=crymt_n+1 if crymt_n<$Frames then Script.SetTimer(1,crymt_m) end end"
$names = @()
foreach ($x in $Variants -split '\|') {
    $name, $cmds = $x -split '=', 2
    $names += $name
    foreach ($q in ($cmds -split ',' | Where-Object { $_.Trim() })) { $c += ';' + $q.Trim() }
    $c += ";#crymt_n=0 g_localActor:SetWorldPos({x=crymt_x0,y=crymt_y0,z=crymt_z0}) g_localActor:SetAngles($a);crymt_wait 3"
    if ($Ao -or $GiTex) { $c += ";crymt_gictl stream 1;crymt_wait 1;crymt_gictl stream 0;crymt_wait 0.5" } # a still second first
    $c += ";crymt_gictl stream 1;#crymt_m();crymt_wait $([math]::Ceiling($Frames / 40.0) + 1);crymt_gictl stream 0;crymt_wait 1"
}
$c += ';crymt_wait 1;quit'
$r = Invoke-GameRun -Mode dlaa -Gi 1 -Map $Map -Commands $c -Out $o -Env $(if ($GiTex) { @{CRYMT_CAPTURE_TAG = 'boil'; CRYMT_CAPTURE_STREAM_GI = '1'} } elseif ($Ao) { @{CRYMT_CAPTURE_TAG = 'boil'; CRYMT_CAPTURE_STREAM_AO = '1'} } else { @{CRYMT_CAPTURE_TAG = 'boil'; CRYMT_CAPTURE_STREAM = '1'} }) -Limit 600 -Dll $Dll -Width $W -Height $H -Pak $env:CRYMT_TESTPAK
"exit $($r.ExitCode) $($r.Seconds) s hang $($r.Hang) crash $($r.Crash) $($r.Problem)"
if (Test-Path "$play\boil_stream.raw") { Move-Item "$play\boil_stream.raw" "$o\stream.raw" -Force }
if (Test-Path "$play\boil_aostream.raw") { Move-Item "$play\boil_aostream.raw" "$o\aostream.raw" -Force }
if (Test-Path "$play\boil_gifullstream.raw") { Move-Item "$play\boil_gifullstream.raw" "$o\aostream.raw" -Force }
$names -join ',' | Set-Content "$o\variants.txt"

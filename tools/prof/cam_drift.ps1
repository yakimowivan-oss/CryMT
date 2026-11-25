# The view after a scripted teleport, logged by the engine's own Lua every 0.25 s from 0.5 s after the angles on: A as the
# scripts did it, B at another place with c_shakeMult 0 (no view shakes: the player held in the air counts as falling), C at
# the first place with g_detachCamera 1 too. Also shows that runs on the hidden desktop draw (frames by the focus log).
# cam_drift.py <Out> reads it.
#   powershell -File tools\prof\cam_drift.ps1 [-Show] [-Dll build\CryMT.dll] [-Out logs\cam_drift]
param([switch]$Show, [string]$Dll = '', [string]$Out = 'D:\Games\Crysis-RE\logs\cam_drift', [string]$Mode = 'dlaa', [string]$Gi = '1')
. "$PSScriptRoot\run_game.ps1"
function Spot([string]$s) {
    $v = $s -split '\s+'
    $pt = [math]::Round([double]$v[3] * [math]::PI / 180, 4); $yw = [math]::Round([double]$v[4] * [math]::PI / 180, 4); $f = [double]$v[2] - 1.2
    $a = "{x=$pt,y=0,z=$yw}"
    "goto $($v[0]) $($v[1]) $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($v[0]),y=$($v[1]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a)"
}
$lua = '#function crymt_f() local p=System.GetViewCameraPos() local d=System.GetViewCameraDir() System.LogAlways(string.format([[CAM %s %.5f %.5f %.5f %.6f %.6f %.6f]],crymt_t,p.x,p.y,p.z,d.x,d.y,d.z)) crymt_n=crymt_n-1 if crymt_n>0 then Script.SetTimer(250,crymt_f) end end'
$s1 = Spot '1139 598 122 -4 31'; $s2 = Spot '1300 1585 106 -2 -16'
$c = "crymt_waitlevel;crymt_wait 2;g_godMode 1;ai_IgnorePlayer 1;$lua;#g_localActor:EnablePhysics(false);crymt_wait 1;" +
     "$s1;crymt_wait 0.5;#crymt_t=[[A]] crymt_n=32 crymt_f();crymt_wait 8.5;" +
     "c_shakeMult 0;$s2;crymt_wait 0.5;#crymt_t=[[B]] crymt_n=40 crymt_f();crymt_wait 10.5;" +
     "$s1;crymt_wait 0.5;g_detachCamera 1;#crymt_t=[[C]] crymt_n=24 crymt_f();crymt_wait 6.5;quit"
$r = Invoke-GameRun -Mode $Mode -Gi $Gi -Commands $c -Out $Out -Dll $Dll -Show:$Show -Limit 150
$r | Format-List | Out-String
python "$PSScriptRoot\cam_drift.py" $Out

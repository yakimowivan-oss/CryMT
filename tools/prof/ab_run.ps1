# Interleaved A/B/C... in one visible game run at the user's miami view (1920 2035, yaw -117, 18:00).
#   ab_run.ps1 -Tag t -Variants 'a=holdkeep 1;voxcull 1','b=holdkeep 0;voxcull 1' [-Rounds 3] [-Seconds 15] [-Dll build] [-Env 'K=V,K2=V2']
# Each segment: the variant's crymt_gictl commands, 3 s settle, a mark (crymt_gictl segmark <i>), Seconds of frames.
param([string]$Tag, [string[]]$Variants, [int]$Rounds = 3, [int]$Seconds = 15, [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll',
      [string]$Env = '', [string]$Map = 'miami', [double]$Turn = 0, [switch]$NoTeleport)
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'
$Variants = @($Variants | ForEach-Object { $_ -split ',(?=[^,=;]+=)' } | Where-Object { $_ })
$out = "D:\Games\Crysis-RE\logs\ab_20261127\$Tag"
New-Item -ItemType Directory -Force $out | Out-Null
$mt = 'D:\Games\Crysis\CryMT\logs\mt'
$focus = "$mt\crymt_focus.txt"
$start = if (Test-Path $focus) { (Get-Item $focus).Length } else { 0 }
$a = '{x=0.122,y=0,z=-2.042}'
if ($NoTeleport) { $c = "crymt_waitlevel;c_shakeMult 0;#g_localActor:EnablePhysics(false);crymt_wait 10" } else { $c = "crymt_waitlevel;c_shakeMult 0;#g_localActor:EnablePhysics(false);goto 1920 2035 23.8;crymt_wait 1;" +
     "#g_gameRules.game:MovePlayer(g_localActor.id,{x=1920,y=2035,z=23.8},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait 10" }
if ($Turn -ne 0) { $ts = $Turn.ToString([Globalization.CultureInfo]::InvariantCulture); $c += ";#crymt_a=g_localActor:GetAngles() crymt_y=crymt_a.z function crymt_turn() crymt_y=crymt_y+$ts g_localActor:SetAngles({x=0,y=0,z=crymt_y}) Script.SetTimer(1,crymt_turn) end crymt_turn()" }
$names = @()
$k = 0
for ($r = 0; $r -lt $Rounds; $r++) {
    foreach ($v in $Variants) {
        $p = $v -split '=', 2
        foreach ($cmd in ($p[1] -split ';')) { $x = $cmd.Trim(); if ($x.StartsWith('@')) { $c += ";" + $x.Substring(1) } elseif ($x) { $c += ";crymt_gictl $x" } }
        $c += ";crymt_wait 3;crymt_gictl segmark $k;crymt_wait $Seconds"
        $names += $p[0]
        $k++
    }
}
$c += ";crymt_gictl segmark $k;crymt_wait 1;quit"
$envs = @{ CRYMT_FRAMELOG = '1'; CRYMT_GI_STARTTIME = '18' }
foreach ($e in ($Env -split ',' | Where-Object { $_ })) { $kv = $e -split '=', 2; $envs[$kv[0]] = $kv[1] }
$dllArg = @{}
if ($Dll) { $dllArg['Dll'] = $Dll }
$limit = 120 + $Rounds * $Variants.Count * ($Seconds + 4) + 60
$r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map $Map -GameArgs '-mod SandboxX' -Commands $c -Out $out -Limit $limit -Env $envs @dllArg
"{0}: exit {1}, {2:N0} s, problem '{3}'" -f $Tag, $r.ExitCode, $r.Seconds, $r.Problem
foreach ($f in 'crymt_frames.txt', 'crymt_detail.txt', 'crymt_focus.txt') { if (Test-Path "$mt\$f") { Copy-Item "$mt\$f" $out -Force } }
"$start" | Set-Content "$out\focus_start.txt"
($names -join ',') | Set-Content "$out\segments.txt"
python "$PSScriptRoot\ab_report.py" $out
if (Test-Path "$mt\crymt_zdraws.txt") { Copy-Item "$mt\crymt_zdraws.txt" $out -Force }



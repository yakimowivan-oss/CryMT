# The memory check and the poison test (src\crymt\d3d12\memcheck.inc) at the user's two village spots, hidden runs of ~50 s, one
# per variant (environment variables are read at the start): the census' memory lines, crashes, and the captured frames' distance
# from the first variant's (poison_test.py).
#   powershell -File tools\prof\poison_test.ps1 [-Variants 'base|nohold:CRYMT_REPLAYHOLD=0|poison:CRYMT_POISON=all'] [-Dll build\CryMT.dll]
param([string]$Variants = 'base|nohold:CRYMT_REPLAYHOLD=0|nohold2048:CRYMT_REPLAYHOLD=0,CRYMT_SUBMITDRAWS=2048|poison:CRYMT_POISON=all|nohold_poison:CRYMT_REPLAYHOLD=0,CRYMT_POISON=all',
      [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll', [string]$Out = 'D:\Games\Crysis-RE\logs\poison', [string]$Mode = 'dlaa', [string]$Gi = '1',
      [string]$Map = 'village', [string]$Spots = '1139 598 122 -4 31|1300 1585 106 -2 -16', [double]$Settle = 8, [switch]$Wars, [string]$GameArgs = '', [string]$Time = '')
. "$PSScriptRoot\run_game.ps1"
$play = if ($Wars) { 'D:\Games\Crysis Wars\CryMT\logs\play' } else { 'D:\Games\Crysis\CryMT\logs\play' }
$names = @()
foreach ($v in $Variants -split '\|') {
    $name, $set = $v -split ':', 2
    $names += $name
    $env2 = @{}
    foreach ($x in @($set -split ',' | Where-Object { $_ })) { $k, $val = $x -split '=', 2; $env2[$k] = $val }
    if ($Time) { $env2['CRYMT_GI_STARTTIME'] = $Time }
    $c = 'crymt_waitlevel;crymt_wait 2;g_godMode 1;ai_IgnorePlayer 1;c_shakeMult 0;cl_hud 0;r_DisplayInfo 0;e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;' +
         'crymt_gictl memcheck 2;#g_localActor:EnablePhysics(false);crymt_wait 1'
    foreach ($s in $Spots -split '\|' | Where-Object { $_ }) {
        $p = $s.Trim() -split '\s+'
        $pt = [math]::Round([double]$p[3] * [math]::PI / 180, 4); $yw = [math]::Round([double]$p[4] * [math]::PI / 180, 4); $f = [double]$p[2] - 1.2
        $a = "{x=$pt,y=0,z=$yw}"
        $c += ";goto $($p[0]) $($p[1]) $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($p[0]),y=$($p[1]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait $Settle;crymt_capture 1;crymt_wait 2"
    }
    $c += ';crymt_wait 1;quit'
    $before = @(Get-ChildItem $play -File -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
    $o = "$Out\$name"
    $r = Invoke-GameRun -Mode $Mode -Gi $Gi -Map $Map -Commands $c -Out $o -Dll $Dll -Env $env2 -Limit 150 -Wars:$Wars -GameArgs $GameArgs
    '{0,-14} exit {1} {2} s  problem: {3}' -f $name, $r.ExitCode, $r.Seconds, $r.Problem
    $k = 0
    Get-ChildItem $play -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -match '_c1\.ppm$' } | Sort-Object Name | ForEach-Object { $k++; Move-Item $_.FullName "$o\shot$k.ppm" -Force }
    Select-String -Path "$o\d3d10_census.txt" -Pattern 'memory check|poison \(|lists between|replays skipped' -ErrorAction SilentlyContinue | ForEach-Object { '    ' + $_.Line.Trim() }
    Select-String -Path "$o\d3d12.txt" -Pattern '^memory check|^poison|device removed|Present failed' -ErrorAction SilentlyContinue | Select-Object -First 3 | ForEach-Object { '      ' + $_.Line }
}
python "$PSScriptRoot\poison_test.py" $Out ($names -join ',')
& "$PSScriptRoot\logs_trim.ps1" -Keep 2 | Out-Null

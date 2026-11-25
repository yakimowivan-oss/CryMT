# The cost of a live switch (crymt_gictl): its values in turns at one still place of one hidden run, frames per window counted
# (the focus log), $Rounds times; the median window's frame time per value. FPS is only comparable within the run.
#   powershell -File tools\prof\gictl_cost.ps1 -Key memcheck -Values '0,1,2' [-Seconds 5] [-Rounds 5]
param([string]$Key = 'memcheck', [string]$Values = '0,1,2', [double]$Seconds = 5, [int]$Rounds = 5, [string]$Spot = '1300 1585 106 -2 -16', [string]$Map = 'village',
      [string]$Mode = 'dlaa', [string]$Gi = '1', [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll', [string]$Out = 'D:\Games\Crysis-RE\logs\gictl_cost', [switch]$Show)
. "$PSScriptRoot\run_game.ps1"
$v = @($Values -split ',')
$p = $Spot -split '\s+'
$pt = [math]::Round([double]$p[3] * [math]::PI / 180, 4); $yw = [math]::Round([double]$p[4] * [math]::PI / 180, 4); $f = [double]$p[2] - 1.2
$a = "{x=$pt,y=0,z=$yw}"
$c = "crymt_waitlevel;crymt_wait 2;g_godMode 1;ai_IgnorePlayer 1;c_shakeMult 0;e_wind 0;#g_localActor:EnablePhysics(false);crymt_wait 1;goto $($p[0]) $($p[1]) $f;crymt_wait 1;" +
     "#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($p[0]),y=$($p[1]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait 8"
for ($k = 0; $k -lt $Rounds; $k++) { for ($i = 0; $i -lt $v.Count; $i++) { $x = $v[($i + $k) % $v.Count]; $c += ";crymt_gictl $Key $x;crymt_wait $Seconds" } }
$c += ";crymt_gictl $Key $($v[0]);quit"
$r = Invoke-GameRun -Mode $Mode -Gi $Gi -Map $Map -Commands $c -Out $Out -Dll $Dll -Limit ([int](90 + $Rounds * $v.Count * $Seconds)) -Show:$Show
"exit $($r.ExitCode) $($r.Seconds) s $($r.Problem)"
$lines = Get-Content "$Out\crymt_focus.txt"
$from = ($lines | Select-String -Pattern '^framework ' | Select-Object -Last 1).LineNumber
$marks = @($lines | Select-Object -Skip $from | Select-String -Pattern "^frame (\d+): crymt_gictl $Key ([\d.]+)" | ForEach-Object { , @([int]$_.Matches[0].Groups[1].Value, [double]$_.Matches[0].Groups[2].Value) })
$by = @{}
for ($i = 0; $i + 1 -lt $marks.Count; $i++) { $by[$marks[$i][1]] = @($by[$marks[$i][1]]) + ($marks[$i + 1][0] - $marks[$i][0]) }
foreach ($x in $by.Keys | Sort-Object) {
    $n = @($by[$x] | Where-Object { $_ } | Sort-Object)
    $med = $n[[int][math]::Floor($n.Count / 2)]
    '{0} {1}: {2:N3} ms a frame (median of {3} windows; frames {4})' -f $Key, $x, (1000 * $Seconds / $med), $n.Count, ($n -join ' ')
}

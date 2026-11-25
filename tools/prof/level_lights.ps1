# Where a level's lamps are: one hidden run per level writes every light entity's position to Game.log; lamp_clusters.py then picks the
# densest places (the user, 2026-11-25: "странности ... местами где много источников света") as spots for user_bugs.ps1.
#   powershell -File tools\prof\level_lights.ps1 -Maps village,harbor [-GameArgs '+sv_gamerules SinglePlayer']
param([string[]]$Maps = @('village'), [string]$GameArgs = '', [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll')
. "$PSScriptRoot\run_game.ps1"
$Maps = @($Maps | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
foreach ($m in $Maps) {
    $o = "D:\Games\Crysis-RE\logs\lamps\$($m -replace '[/ ]', '_')"
    New-Item -ItemType Directory -Force $o | Out-Null
    $lua = '#crymt_e=System.GetEntities() for i,e in pairs(crymt_e) do local c=e.class or [[?]] if string.find(c,[[Light]]) or string.find(c,[[Spawn]]) then local p=e:GetWorldPos() System.LogAlways(string.format([[CRYMTLAMP %s %s %.1f %.1f %.1f]],c,string.gsub(e:GetName(),[[ ]],[[_]]),p.x,p.y,p.z)) end end'
    $c = "crymt_waitlevel;crymt_wait 3;$lua;crymt_wait 1;quit"
    $r = Invoke-GameRun -Mode 'dlaa' -Gi '0' -Map $m -GameArgs $GameArgs -Commands $c -Out $o -Limit 240 -Dll $Dll -Width 1280 -Height 720 -Pak ''
    $n = @(Select-String -Path "$o\Game.log" -Pattern 'CRYMTLAMP' -ErrorAction SilentlyContinue).Count
    "$m exit $($r.ExitCode) $($r.Seconds) s hang $($r.Hang) crash $($r.Crash) $($r.Problem) lamps+spawns $n"
}

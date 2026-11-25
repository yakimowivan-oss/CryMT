# The GI's own flicker at a still view, variants within ONE run (2026-11-25, the user's village spots): the player put at each
# CamPos with the view angles the overlay shows, no view shakes (c_shakeMult 0: the 35 s of camera drift), $Settle s, then per variant its
# commands, $Wait s, $Record s of the GI stream (CRYMT_GISTREAM: the filtered GI and distances of every frame; tools\prof\
# gistream.py). The user's ini as it is. Results: $Out\gistream.raw, crymt_focus.txt (the marks), census and stats.
#   powershell -File tools\prof\gi_flicker.ps1 -Tag gf1 -Spots '1139 598 122 -4 31|1300 1585 106 -2 -16' -Variants 'base=|novox=gictl gitest 240'
# A variant's commands: separated by ','; 'gictl ' is short for 'crymt_gictl '. -Frames 8: the presented frames too (1/8 size).
param([string]$Tag = 'gf1', [string]$Map = 'village', [string]$Spots = '1139 598 122 -4 31|1300 1585 106 -2 -16',
      [string]$Variants = 'base=', [string]$Pre = '', [double]$Settle = 8, [double]$Wait = 5, [double]$Record = 8,
      [int]$Width = 2560, [int]$Height = 1440, [int]$Frames = 0, [string]$Out = '', [string]$ExtraArgs = '', [hashtable]$Env2 = @{}, [int]$Limit = 420, [int]$Stream = 1)
$g = 'D:\Games\Crysis'
if (Get-Process Crysis, SandboxX, Editor, EditorLauncher -ErrorAction SilentlyContinue) { 'game or editor running: stop'; return }
if (-not $Out) { $Out = "D:\Games\Crysis-RE\logs\gi_flicker\$Tag" }
New-Item -ItemType Directory -Force $Out | Out-Null
$play = "$g\CryMT\logs\play"
$before = @(Get-ChildItem $play -File | ForEach-Object { $_.Name })
$c = "crymt_gictl stream 0;crymt_waitlevel;crymt_wait 2;g_godMode 1;ai_IgnorePlayer 1;c_shakeMult 0;#g_localActor:EnablePhysics(false);crymt_wait 1"
if ($Pre) { $c += ";$Pre" }
$k = 0
foreach ($spot in $Spots -split '\|') {
    $k++
    $v = $spot.Trim() -split '\s+'
    $pt = [math]::Round([double]$v[3] * [math]::PI / 180, 4); $yw = [math]::Round([double]$v[4] * [math]::PI / 180, 4); $f = [double]$v[2] - 1.2
    $a = "{x=$pt,y=0,z=$yw}"
    $c += ";goto $($v[0]) $($v[1]) $f;crymt_wait 1;#g_gameRules.game:MovePlayer(g_localActor.id,{x=$($v[0]),y=$($v[1]),z=$f},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait $Settle"
    foreach ($x in $Variants -split '\|') {
        $name, $cmd = $x -split '=', 2
        foreach ($q in ($cmd -split ',' | Where-Object { $_.Trim() })) { $c += ';' + ($q.Trim() -replace '^gictl ', 'crymt_gictl ') }
        # the mark: the focus log keeps the gictl line with its frame; stream 1 / 0 around the record
        $c += ";crymt_wait $Wait;crymt_gictl stream 1;crymt_wait $Record;crymt_gictl stream 0"
        "${k}: $name"
    }
}
$c += ';crymt_wait 2;quit'
"commands: $($c.Length)"
if ($c.Length -gt 8000) { 'too long'; return }
$vars = @{CRYMT_TESTCMDSEC = '0'; CRYMT_TESTCMD = $c; CRYMT_GISTREAM = "$Stream"}
if ($Frames) { $vars['CRYMT_CAPTURE_STREAM'] = "$Frames" }
foreach ($e in $Env2.Keys) { $vars[$e] = $Env2[$e] }
foreach ($e in $vars.Keys) { Set-Item "Env:$e" $vars[$e] }
$p = Start-Process "$g\Bin64\Crysis.exe" -ArgumentList "-dx10 -DEVMODE -crymt=dlaa -crymt-gi=1 +r_Width $Width +r_Height $Height +r_Fullscreen 0 +map $Map +mov_NoCutscenes 1 +hud_startPaused 0 +r_vsync 0 $ExtraArgs" -WorkingDirectory "$g\Bin64" -PassThru
foreach ($e in $vars.Keys) { Remove-Item "Env:$e" -ErrorAction SilentlyContinue }
if (-not $p.WaitForExit($Limit * 1000)) { Stop-Process -Id $p.Id -Force; 'force-stopped' } else { "exit code $($p.ExitCode)" }
Start-Sleep -Seconds 2
foreach ($n in 'crymt_focus.txt', 'crymt_stats.txt', 'd3d10_census.txt', 'd3d12.txt') { Copy-Item "$g\CryMT\logs\mt\$n" "$Out\$n" -Force -ErrorAction SilentlyContinue }
Get-ChildItem $play -File | Where-Object { $before -notcontains $_.Name } | ForEach-Object {
    if ($_.Name -match '(gistream|voxstream|stream)\.raw$') { Move-Item $_.FullName "$Out\$($Matches[1]).raw" -Force }
}
Get-ChildItem $Out -Filter *.raw | ForEach-Object { "$($_.Name) $([math]::Round($_.Length / 1MB)) MB" }

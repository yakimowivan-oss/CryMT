# The poison test (CRYMT_POISON=all) where memory is let go most, hidden runs of 30-100 s: the D3D12 presets, level changes and
# resolution changes, save and load, Wars; the memory check's numbers, hangs and crashes of each. (MT only has no D3D12 back end.)
#   powershell -File tools\prof\poison_matrix.ps1 [-Only 'levels,save'] [-Poison all]
param([string]$Only = '', [string]$Poison = 'all', [string]$Build = 'D:\Games\Crysis-RE\build', [string]$Out = 'D:\Games\Crysis-RE\logs\poison_matrix')
. "$PSScriptRoot\run_game.ps1"
$walk = 'c_shakeMult 0;g_godMode 1;ai_IgnorePlayer 1'
$sw = @{Wars = $true; Map = 'multiplayer/IA/Steelmill s'; GameArgs = '+sv_gamerules InstantAction'}
$runs = [ordered]@{
    dx12     = @{Mode = 'dx12'; Gi = '0'; Commands = "crymt_waitlevel;$walk;crymt_wait 12;quit"}
    dlaa     = @{Mode = 'dlaa'; Gi = '0'; Commands = "crymt_waitlevel;$walk;crymt_wait 12;quit"}
    harbor   = @{Mode = 'dlaa'; Gi = '1'; Map = 'harbor'; Commands = "crymt_waitlevel;$walk;crymt_wait 15;quit"}
    levels   = @{Mode = 'dlaa'; Gi = '1'; Commands = "crymt_waitlevel;crymt_wait 4;map mine;crymt_wait 1;crymt_waitlevel;crymt_wait 5;map island;crymt_wait 1;crymt_waitlevel;crymt_wait 5;map village;crymt_wait 1;crymt_waitlevel;crymt_wait 5;quit"}
    resize   = @{Mode = 'dlaa'; Gi = '1'; Commands = 'crymt_waitlevel;crymt_wait 4;r_Width 1920;r_Height 1080;crymt_wait 5;r_Width 2560;r_Height 1440;crymt_wait 5;r_Width 1280;r_Height 720;crymt_wait 4;quit'}
    save     = @{Mode = 'dlaa'; Gi = '1'; Commands = 'crymt_waitlevel;crymt_wait 4;log_Verbosity 3;log_FileVerbosity 3;save crymt_poison;crymt_wait 3;goto 1300 1585 110;crymt_wait 3;loadLastSave;crymt_wait 8;quit'}
    aa       = @{Mode = 'dlaa'; Gi = '1'; Commands = 'crymt_waitlevel;crymt_wait 3;crymt_gictl aa 0;crymt_wait 2;crymt_gictl aa 1;crymt_wait 2;crymt_gictl aa 2;crymt_wait 2;crymt_gictl aa 4;crymt_wait 2;crymt_gictl aa 5;crymt_wait 2;crymt_gictl aa 6;crymt_wait 2;crymt_gictl aa 7;crymt_wait 2;crymt_gictl gi 0;crymt_wait 2;crymt_gictl gi 1;crymt_wait 3;quit'}
    wars     = @{Mode = 'dlaa'; Gi = '1'; Commands = "crymt_waitlevel;crymt_wait 12;quit"} + $sw
    warsdx12 = @{Mode = 'dx12'; Gi = '0'; Commands = "crymt_waitlevel;crymt_wait 12;quit"} + $sw
}
$expect = @{levels = @('Game.log', 'Level \S+ loading time', 4); save = @('Game.log', "LoadGame: '.*done", 1); resize = @('d3d12.txt', '^ResizeBuffers ', 4)
            aa = @('crymt_focus.txt', 'anti-aliasing mode', 7); wars = @('d3d10_census.txt', 'GI [1-9]\d*, voxel updates', 1); harbor = @('Game.log', 'Level harbor loading time', 1)}
$bad = 0
foreach ($n in $runs.Keys) {
    if ($Only -and ($Only -split ',') -notcontains $n) { continue }
    $a = $runs[$n]
    $o = "$Out\$n"
    Remove-Item $o -Recurse -Force -ErrorAction SilentlyContinue
    $r = Invoke-GameRun @a -Out $o -Env @{CRYMT_POISON = $Poison} -Dll $(if ($a.Wars) { "$Build\CryMT_Wars.dll" } else { "$Build\CryMT.dll" }) -Limit 240
    $c = Select-String -Path "$o\d3d10_census.txt" -Pattern 'memory check: replays of reused memory (\d+).* running replay (\d+), replays of bytes written since the draw (\d+).*replays looked at (\d+)' -ErrorAction SilentlyContinue | Select-Object -First 1
    $p = Select-String -Path "$o\d3d10_census.txt" -Pattern 'objects; objects written after their release (\d+)' -ErrorAction SilentlyContinue | Select-Object -First 1
    $m = if ($c) { $c.Matches[0].Groups } else { $null }
    $w = if ($p) { $p.Matches[0].Groups[1].Value } else { '?' }
    $ok = -not $r.Problem -and $m -and ($m[1].Value -eq '0') -and ($m[2].Value -eq '0') -and ($m[3].Value -eq '0') -and $w -eq '0'
    # what the run was for did happen (a 'load' without the extension did nothing and the run looked fine)
    if ($expect[$n]) {
        $file, $pattern, $count = $expect[$n]
        $seen = @(Select-String -Path "$o\$file" -Pattern $pattern -ErrorAction SilentlyContinue).Count
        if ($seen -lt $count) { $ok = $false; $r.Problem += " '$pattern' seen $seen times, expected $count" }
    }
    if (-not $ok) { $bad++ }
    '{0,-9} {1,-4} {2,4} s  reused {3}, freed early {4}, rewritten {5}, objects written {6}; replays looked at {7}  {8}' -f $n, $(if ($ok) { 'ok' } else { 'BAD' }), $r.Seconds,
        $(if ($m) { $m[1].Value }), $(if ($m) { $m[2].Value }), $(if ($m) { $m[3].Value }), $w, $(if ($m) { $m[4].Value }), $r.Problem
    Select-String -Path "$o\d3d12.txt" -Pattern '^memory check|^poison:|device removed|Present failed|heap|^D3D12 (ERROR|WARNING)' -ErrorAction SilentlyContinue |
        Where-Object { $_.Line -notmatch '^heaps at' } | Select-Object -First 3 | ForEach-Object { '      ' + $_.Line.Substring(0, [math]::Min(200, $_.Line.Length)) }
}
if ($bad) { "BAD: $bad" } else { 'all ok' }

# Resolution changes in the game and level changes, one run (2026-11-26: r_Width from the console stopped the picture for good;
# the voxel replays' memory hold): village, 1920x1080 and back, mine, 123. Ends at the first record in crymt_hang.txt.
#   powershell -File tools\prof\resize_test.ps1
param([string]$Maps = 'mine,123', [string]$Extra = '-mod SandboxX', [switch]$NoResize)
$g = 'D:\Games\Crysis'
if (Get-Process Crysis, SandboxX, Editor -ErrorAction SilentlyContinue) { 'running: stop'; return }
$env:CRYMT_TESTCMDSEC = '0'
$c = 'crymt_waitlevel;crymt_wait 8;r_Width 1920;r_Height 1080;crymt_wait 6;r_Width 2560;r_Height 1440;crymt_wait 6'
if ($NoResize) { $c = 'crymt_waitlevel;crymt_wait 20' }
foreach ($m in $Maps -split ',' | Where-Object { $_ }) { $c += ";map $m;crymt_wait 3;crymt_waitlevel;crymt_wait 10" }
$env:CRYMT_TESTCMD = "$c;quit"
$p = Start-Process "$g\Bin64\Crysis.exe" -ArgumentList "-dx10 -DEVMODE -crymt=dlaa -crymt-gi=1 +r_Width 2560 +r_Height 1440 +r_Fullscreen 0 +map village +mov_NoCutscenes 1 +g_godMode 1 +r_vsync 0 $Extra" -WorkingDirectory "$g\Bin64" -PassThru
Remove-Item Env:CRYMT_TESTCMD, Env:CRYMT_TESTCMDSEC
$t0 = Get-Date
while (-not $p.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 260) {
    Start-Sleep 5
    if ((Get-Item $g\CryMT\logs\mt\crymt_hang.txt).LastWriteTime -gt $t0.AddSeconds(5)) { "hang record"; Start-Sleep 3; break }
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; 'own run stopped by force' } else { "exit code $($p.ExitCode) after $([int]((Get-Date) - $t0).TotalSeconds) s" }
Start-Sleep 2
$f = Get-Content $g\CryMT\logs\mt\crymt_focus.txt
$from = ($f | Select-String -Pattern '^framework ' | Select-Object -Last 1).LineNumber
$f | Select-Object -Skip $from | Select-String -Pattern "console command 'r_(Width|Height)|console command 'map|put off|nothing to do|system event" | Select-Object -Last 24 | ForEach-Object { $_.Line.Substring(0, [math]::Min(170, $_.Line.Length)) }
Select-String -Path $g\CryMT\logs\mt\d3d12.txt -Pattern 'six directions|device removed|failed [08]|GI targets|heaps at' | Select-Object -Last 9 | ForEach-Object { $_.Line.Substring(0, [math]::Min(190, $_.Line.Length)) }
Select-String -Path $g\CryMT\logs\mt\d3d10_census.txt -Pattern 'lists between|replays skipped' | ForEach-Object { $_.Line }

# The shader pak built by build\CryMTLauncher.exe (--gi-install) in a folder of its own, not in the game: logs\pak\Game\zzCryMT.pak and
# logs\pak\CryMT\paks. For test runs: user_bugs.ps1 -Pak logs\pak\Game\zzCryMT.pak (it lies in Game\ as zzzCryMTtest.pak, a
# later name, only while the run lasts). Nothing of the player's is written.
#   powershell -File tools\prof\make_pak.ps1 [-NoCustom]
param([switch]$NoCustom)
$t = 'D:\Games\Crysis-RE\logs\pak'
New-Item -ItemType Directory -Force "$t\Game", "$t\CryMT\cache\usershaders_backup" | Out-Null # the backup there: the user's cache is not copied
Copy-Item D:\Games\Crysis\Game\Shaders.pak "$t\Game" -Force
Copy-Item D:\Games\Crysis-RE\build\CryMTLauncher.exe "$t\CryMT" -Force
Remove-Item "$t\CryMT\custom" -Recurse -Force -ErrorAction SilentlyContinue
if (-not $NoCustom -and (Test-Path 'D:\Games\Crysis-RE\custom')) {
    $cFiles = Get-ChildItem 'D:\Games\Crysis-RE\custom\water_foam_*.dds' -ErrorAction SilentlyContinue
    if ($cFiles) {
        New-Item -ItemType Directory -Force "$t\CryMT\custom" | Out-Null
        Copy-Item $cFiles.FullName "$t\CryMT\custom\" -Force
    }
}
Remove-Item "$t\Game\zzCryMT.pak" -ErrorAction SilentlyContinue
Remove-Item "$t\CryMT\cache\gi_install_log.txt" -ErrorAction SilentlyContinue
$p = Start-Process "$t\CryMT\CryMTLauncher.exe" -ArgumentList '--gi-install' -Wait -PassThru
if ($p.ExitCode) { "FAILED, exit $($p.ExitCode): $(Get-Content "$t\CryMT\cache\gi_install_error.txt" -ErrorAction SilentlyContinue)" } else {
    if (Test-Path "$t\CryMT\cache\gi_install_log.txt") { Get-Content "$t\CryMT\cache\gi_install_log.txt" }
    Get-ChildItem "$t\Game\zzCryMT.pak", "$t\CryMT\paks\*.pak" | ForEach-Object { "$($_.FullName) $($_.Length)" }
}

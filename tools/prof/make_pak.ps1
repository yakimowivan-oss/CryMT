# The shader pak built by build\CryMTLauncher.exe (--gi-install) in a folder of its own, not in the game: logs\pak\Game\zzCryMT.pak and
# logs\pak\CryMT\paks. For test runs: user_bugs.ps1 -Pak logs\pak\Game\zzCryMT.pak (it lies in Game\ as zzzCryMTtest.pak, a
# later name, only while the run lasts). Nothing of the player's is written.
#   powershell -File tools\prof\make_pak.ps1
$t = 'D:\Games\Crysis-RE\logs\pak'
New-Item -ItemType Directory -Force "$t\Game", "$t\CryMT\cache\usershaders_backup" | Out-Null # the backup there: the user's cache is not copied
Copy-Item D:\Games\Crysis\Game\Shaders.pak "$t\Game" -Force
Copy-Item D:\Games\Crysis-RE\build\CryMTLauncher.exe "$t\CryMT" -Force
Remove-Item "$t\Game\zzCryMT.pak" -ErrorAction SilentlyContinue
$p = Start-Process "$t\CryMT\CryMTLauncher.exe" -ArgumentList '--gi-install' -Wait -PassThru
if ($p.ExitCode) { "FAILED, exit $($p.ExitCode): $(Get-Content "$t\CryMT\cache\gi_install_error.txt" -ErrorAction SilentlyContinue)" } else { Get-ChildItem "$t\Game\zzCryMT.pak", "$t\CryMT\paks\*.pak" | ForEach-Object { "$($_.FullName) $($_.Length)" } }

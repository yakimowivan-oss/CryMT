# A CryMT.dll per commit, to find in minutes which commit brought a regression: every commit since -Since that touches src\crymt
# (or the given -Commits) is taken out of git into a temporary folder and built there; what is in the archive already is left.
# Output: build\archive\<yyyyMMdd_HHmm>_<hash>.dll (the commit's time, so the names sort by history). ~8 s a commit; below
# normal priority. The shader pak (Game\zzCryMT.pak) and the loader are not archived: an old DLL runs with the installed ones.
#   powershell -File tools\prof\archive_build.ps1 [-Since 2026-11-14] [-Commits 'afa984b,06df864'] [-Max 20]
param([string]$Since = '2026-11-14', [string]$Commits = '', [int]$Max = 0)
$root = 'D:\Games\Crysis-RE'
Set-Location $root
$cxx = "$root\tools\llvm\bin\x86_64-w64-mingw32-clang++.exe"
$archive = "$root\build\archive"
New-Item -ItemType Directory -Force $archive | Out-Null
[Diagnostics.Process]::GetCurrentProcess().PriorityClass = 'BelowNormal' # the compilers inherit it
$list = if ($Commits) { @($Commits -split ',' | ForEach-Object { git log -1 --format='%h %cd' --date=format:%Y%m%d_%H%M $_ }) }
        else { @(git log "--since=$Since" --format='%h %cd' --date=format:%Y%m%d_%H%M -- src/crymt) }
$done = 0; $failed = @(); $had = 0
$t0 = Get-Date
foreach ($line in $list) {
    $hash, $when = $line -split ' '
    $target = "$archive\${when}_$hash.dll"
    if (Test-Path $target) { $had++; continue }
    if ($Max -and $done -ge $Max) { break }
    $tmp = Join-Path $env:TEMP "crymt_archive_$hash"
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $tmp | Out-Null
    git archive -o "$tmp\src.zip" $hash src/crymt
    Expand-Archive "$tmp\src.zip" $tmp -Force
    $files = @(Get-ChildItem "$tmp\src\crymt" -Filter *.cpp -File | Where-Object { $_.Name -ne 'Inject.cpp' })
    $procs = foreach ($f in $files) {
        $a = "-std=c++17 -O2 -w -static -I$root\sdk\streamline-v2.14.16\include -I$root\sdk\renderdoc -c `"$($f.FullName)`" -o `"$tmp\$($f.Name).o`""
        $p = Start-Process $cxx $a -NoNewWindow -PassThru -RedirectStandardError "$tmp\$($f.Name).log"; $null = $p.Handle; $p
    }
    $procs | ForEach-Object { $_.WaitForExit() }
    $objs = ($files | ForEach-Object { "`"$tmp\$($_.Name).o`"" }) -join ' '
    $p = Start-Process $cxx "-static -shared $objs -luser32 -luuid -ldxgi -lgdi32 -o `"$tmp\CryMT.dll`"" -NoNewWindow -PassThru -RedirectStandardError "$tmp\link.log"; $null = $p.Handle
    $p.WaitForExit()
    if ($p.ExitCode -eq 0) { Move-Item "$tmp\CryMT.dll" $target -Force; $done++ }
    else { $failed += $hash; "failed $hash"; Get-Content "$tmp\*.log" | Select-String 'error' | Select-Object -First 3 }
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
$n = @(Get-ChildItem $archive -Filter *.dll).Count
'{0} built, {1} there before, {2} failed, {3} of {4} commits, {5:N0} s; archive {6} files, {7:N0} MB' -f $done, $had, $failed.Count, ($done + $had), $list.Count,
    ((Get-Date) - $t0).TotalSeconds, $n, ((Get-ChildItem $archive -Filter *.dll | Measure-Object Length -Sum).Sum / 1MB)

# Builds every CryMT binary with llvm-mingw into build\ (see BUILDING.md for the toolchain and the SDK headers).
#   powershell -ExecutionPolicy Bypass -File build.ps1 [-Only CryMT,Launcher,...] [-Out <folder>]
# Parts: CryMT (CryMT.dll), Loader (dbghelp.dll for Bin64),
# Report (CryMTReport.exe: crash reports), Launcher (CryMTLauncher.exe: UI + GI shader install), Sign (CryMTSign.exe: release signing),
# Inject (Inject.exe: development launches).
# Every source file is its own compiler process, as many at once as the PC has threads (one call for all files took 22 s a
# DLL); the objects go to <Out>\obj\<part>.
#   -Symbols: with debug info (-g), for naming profiler addresses by source line (llvm-symbolizer); build it into another
#   -Out (e.g. build\sym) from the same source as the DLL that was profiled.
param([string[]]$Only = @(), [string]$Out = "$PSScriptRoot\build", [switch]$Symbols)
$ErrorActionPreference = 'Stop'
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$root = $PSScriptRoot
$cxx = "$root\tools\llvm\bin\x86_64-w64-mingw32-clang++.exe"
$windres = "$root\tools\llvm\bin\x86_64-w64-mingw32-windres.exe"
if (-not (Test-Path $cxx)) { throw "llvm-mingw not found at $cxx (BUILDING.md)" }
New-Item -ItemType Directory -Force $Out | Out-Null
$common = @('-std=c++17', '-O2', '-Wall', '-Wno-unknown-pragmas', '-static')
if ($Symbols) { $common += '-g' }
$crymt = "$root\src\crymt"
$launcher = "$root\src\launcher"
$dllArgs = @('-Wno-unused-but-set-global', '-Wno-unused-function', "-I$root\sdk\streamline-v2.14.16\include", "-I$root\sdk\renderdoc")
$dllFiles = 'CryMT.cpp', 'D3DLayer.cpp', 'D3D12Backend.cpp', 'Dlss.cpp', 'ZPass.cpp', 'Paths.cpp', 'Window.cpp', 'RenderDocCapture.cpp',
            'MemoryFix.cpp', 'Pbr.cpp', 'Fsr.cpp'
$dllLibs = @('-luser32', '-luuid', '-ldxgi', '-lgdi32')
# Args: for the compiler; Src: the files compiled; Link: for the linker only.
$parts = [ordered]@{
    CryMT    = @{Out = 'CryMT.dll'; Args = $dllArgs; Src = @($dllFiles | ForEach-Object { "$crymt\$_" }); Link = @('-shared') + $dllLibs}
    # Crysis Wars 6729: the same source with the Wars addresses (tools\build_wars.py makes src\crymt_wars first).
    CryMTWars = @{Out = 'CryMT_Wars.dll'; Args = $dllArgs; Src = @($dllFiles | ForEach-Object { "$root\src\crymt_wars\$_" }); Link = @('-shared') + $dllLibs}
    Loader   = @{Out = 'dbghelp.dll'; Args = @(); Src = @("$crymt\proxy\DbgHelpProxy.cpp", "$crymt\proxy\Background.cpp", "$crymt\proxy\DbgHelpStubs.S"); Link = @('-shared', '-luser32', "$crymt\proxy\DbgHelp.def")}
    Report   = @{Out = 'CryMTReport.exe'; Args = @('-municode'); Src = @("$crymt\report\Report.cpp"); Rc = "$launcher\crymt.rc"; Link = @('-municode', '-mwindows', '-luser32', '-lshell32')}
    Launcher = @{Out = 'CryMTLauncher.exe'; Args = @('-municode', "-I$root\sdk\webview2\pkg\build\native\include", "-I$launcher", "-I$crymt\settings"); Src = @("$launcher\Launcher.cpp", "$crymt\settings\Settings.cpp"); Rc = "$launcher\crymt.rc"
                 Link = @('-municode', '-mwindows', '-luser32', '-lole32', '-lshell32', '-ldwmapi', '-lversion', '-lgdi32', '-luuid', '-lwinhttp', '-lbcrypt', '-lshlwapi', '-ladvapi32')}
    Sign     = @{Out = 'CryMTSign.exe'; Args = @('-municode'); Src = @("$launcher\sign\CryMTSign.cpp"); Link = @('-municode', '-lbcrypt')}
    Inject   = @{Out = 'Inject.exe'; Args = @('-municode'); Src = @("$crymt\Inject.cpp"); Link = @('-municode')}
}

# One compiler process; its messages go to a file (PowerShell 5.1 would turn stderr lines into errors).
function Start-Compiler([string[]]$Arguments, [string]$Log) {
    $line = ($Arguments | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $p = Start-Process -FilePath $cxx -ArgumentList $line -NoNewWindow -PassThru -RedirectStandardError $Log
    $null = $p.Handle # kept, or ExitCode is empty after the exit
    $p
}
function Show-Messages([string]$Log) {
    Get-Content $Log -ErrorAction SilentlyContinue | Where-Object { $_ -notmatch '^In file included|note:' } | ForEach-Object { "  $_" }
}

$names = @($parts.Keys | Where-Object { -not $Only.Count -or $Only -contains $_ })
$t0 = Get-Date
$jobs = @()
foreach ($name in $names) {
    $dir = Join-Path $Out "obj\$name"
    New-Item -ItemType Directory -Force $dir | Out-Null
    foreach ($src in $parts[$name].Src) {
        while (@($jobs | Where-Object { -not $_.Proc.HasExited }).Count -ge [Environment]::ProcessorCount) { Start-Sleep -Milliseconds 30 }
        $obj = Join-Path $dir ([IO.Path]::GetFileName($src) + '.o')
        Remove-Item $obj -ErrorAction SilentlyContinue # a failed compile must not link the previous object
        $jobs += [pscustomobject]@{Part = $name; Obj = $obj; Log = "$obj.log"; Proc = Start-Compiler ($common + $parts[$name].Args + @('-c', $src, '-o', $obj)) "$obj.log"}
    }
}
$failed = 0
foreach ($name in $names) {
    $mine = @($jobs | Where-Object { $_.Part -eq $name })
    $bad = 0
    foreach ($j in $mine) {
        $j.Proc.WaitForExit()
        Show-Messages $j.Log
        if ($j.Proc.ExitCode -ne 0) { $bad++ }
    }
    $target = Join-Path $Out $parts[$name].Out
    $resObjs = @()
    if (-not $bad -and $parts[$name].Rc) {
        $resObj = Join-Path $Out "obj\$name\icon.res.o"
        & $windres -I $launcher -i $parts[$name].Rc -o $resObj -O coff 2>&1 | Out-Null
        if ($LASTEXITCODE -ne 0) { $bad++ } else { $resObjs += $resObj }
    }
    if (-not $bad) {
        $log = Join-Path $Out "obj\$name\link.log"
        $p = Start-Compiler ($common + @($mine | ForEach-Object { $_.Obj }) + $resObjs + $parts[$name].Link + @('-o', $target)) $log
        $p.WaitForExit()
        Show-Messages $log
        if ($p.ExitCode -ne 0) { $bad++ }
    }
    if ($bad) { "FAILED  $name"; $failed++; continue }
    "{0,-9} {1,-20} {2,8:N0} bytes  {3,4:N1} s" -f $name, $parts[$name].Out, (Get-Item $target).Length, ((Get-Date) - $t0).TotalSeconds
}
if ($failed) { exit 1 }

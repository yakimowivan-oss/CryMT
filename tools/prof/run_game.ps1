# One test run of the game, for other scripts (dot-source it): . "$PSScriptRoot\run_game.ps1"; Invoke-GameRun ...
# By default the game runs on a desktop of its own (CRYMT_BACKGROUND=1, the loader's src\crymt\proxy\Background.cpp): no
# window, no mouse, no keys, no sound, below normal priority: the user goes on working. FPS measured that way counts only if nothing else runs;
# -Show: a normal window in the foreground.
# The engine's user folder (Documents\My Games\...) is a copy in D:\Games\Crysis-RE\testuser (CRYMT_USERDOCS): the player's
# game.cfg and profiles copied before every run, the shader cache shared by a junction, no saves: tests leave the player's alone
# (checked after the run: game.cfg, profiles and saves unchanged).
#   $r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map village -Commands 'crymt_waitlevel;crymt_wait 5;quit' -Out <folder> [-Env @{...}]
#        [-Wars -Map multiplayer/IA/Steelmill] [-Dll <a CryMT.dll to run instead of the installed one>] [-Limit 300] [-Show]
# Result: ExitCode (or 'forced'), Seconds, Hang / Crash (new hang records / reports), Problem (empty when nothing is wrong).
# Out gets this run's logs: focus, stats, census, d3d12, zpass, hang (its new part), Game.log.
if (-not ('CryMTTest.Desk' -as [type])) {
    Add-Type @"
using System;
using System.Runtime.InteropServices;
namespace CryMTTest {
public static class Desk {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  struct STARTUPINFO { public int cb; public string lpReserved, lpDesktop, lpTitle; public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError; }
  [StructLayout(LayoutKind.Sequential)]
  struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
  [DllImport("user32", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern IntPtr CreateDesktopW(string name, IntPtr device, IntPtr devmode, int flags, uint access, IntPtr attributes);
  [DllImport("user32")] static extern bool CloseDesktop(IntPtr desk);
  [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern bool CreateProcessW(string app, string cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, IntPtr env, string dir, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
  [DllImport("kernel32")] static extern bool CloseHandle(IntPtr h);
  static IntPtr desk;
  // Starts the command line on the desktop "crymt_test" (made here, kept until Close); returns the process id.
  public static int Start(string cmd, string dir, bool hidden, bool normalPriority = false) {
    var si = new STARTUPINFO(); si.cb = Marshal.SizeOf(typeof(STARTUPINFO));
    uint flags = 0;
    if (hidden) {
      desk = CreateDesktopW("crymt_test", IntPtr.Zero, IntPtr.Zero, 0, 0x10000000, IntPtr.Zero);
      if (desk == IntPtr.Zero) throw new System.ComponentModel.Win32Exception();
      si.lpDesktop = "WinSta0\\crymt_test";
      flags = normalPriority ? 0u : 0x4000u; // NORMAL or BELOW_NORMAL_PRIORITY_CLASS
    }
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(null, cmd, IntPtr.Zero, IntPtr.Zero, false, flags, IntPtr.Zero, dir, ref si, out pi)) throw new System.ComponentModel.Win32Exception();
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return pi.dwProcessId;
  }
  public static void Close() { if (desk != IntPtr.Zero) { CloseDesktop(desk); desk = IntPtr.Zero; } }
}}
"@
}

function Invoke-GameRun {
    param([string]$Mode = 'dlaa', [string]$Gi = '', [string]$Map = 'village', [string]$Commands = 'crymt_waitlevel;crymt_wait 5;quit', [string]$Out = '',
          [hashtable]$Env = @{}, [string]$GameArgs = '', [switch]$Wars, [string]$Dll = '', [string]$Pak = $env:CRYMT_TESTPAK, [int]$Limit = 300, [switch]$Show,
          [int]$Width = 2560, [int]$Height = 1440, [switch]$NormalPriority)
    # The loader knows off / mt / dx12 / dlaa only; anything else (2026-11-27: 'full') starts the game WITHOUT CryMT, silently.
    # Full = -Mode dlaa -Gi 1.
    if ($Mode -notin 'off', 'mt', 'dx12', 'dlaa') { throw "unknown -Mode '$Mode' (off, mt, dx12, dlaa; Full = -Mode dlaa -Gi 1)" }
    $g = if ($Wars) { 'D:\Games\Crysis Wars' } else { 'D:\Games\Crysis' }
    if (Get-Process Crysis, SandboxX, Editor, EditorLauncher -ErrorAction SilentlyContinue) { throw 'the game or an editor is running' }
    if (-not (Test-Path "$g\Bin64\dbghelp.dll")) { throw "no $g\Bin64\dbghelp.dll (the CryMT loader)" }
    if ($Commands.Length -gt 8000) { throw "the test commands are $($Commands.Length) characters (at most 8191)" }
    $mt = "$g\CryMT\logs\mt"
    $docs = [Environment]::GetFolderPath('MyDocuments')
    $testDocs = 'D:\Games\Crysis-RE\testuser'
    foreach ($n in 'Crysis', 'Crysis Wars') {
        $from = "$docs\My Games\$n"; $to = "$testDocs\My Games\$n"
        if (-not (Test-Path $from)) { continue }
        New-Item -ItemType Directory -Force $to | Out-Null
        Remove-Item "$to\SaveGames", "$to\Profiles" -Recurse -Force -ErrorAction SilentlyContinue
        Copy-Item "$from\game.cfg" $to -Force -ErrorAction SilentlyContinue
        Copy-Item "$from\Profiles" $to -Recurse -Force -ErrorAction SilentlyContinue
        if (-not (Test-Path "$to\Shaders") -and (Test-Path "$from\Shaders")) { New-Item -ItemType Junction -Path "$to\Shaders" -Target "$from\Shaders" | Out-Null }
    }
    $mine = { @(Get-ChildItem "$docs\My Games\Crysis", "$docs\My Games\Crysis Wars" -Recurse -File -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName -notmatch '\\Shaders\\' } | ForEach-Object { "$($_.FullName)|$($_.LastWriteTimeUtc.Ticks)" }) }
    $userBefore = & $mine
    $hangFile = "$mt\crymt_hang.txt"
    $hangFrom = if (Test-Path $hangFile) { (Get-Item $hangFile).Length } else { 0 }
    $reports = @(Get-ChildItem "$g\CryMT\reports" -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
    $installed = if ($Wars) { "$g\CryMT\CryMT_Wars.dll" } else { "$g\CryMT\CryMT.dll" }; $kept = "$installed.run_game"
    $testPak = "$g\Game\zzzCryMTtest.pak" # -Pak / CRYMT_TESTPAK (make_pak.ps1): over the installed zzCryMT.pak in runs with the GI, gone after them
    if (Test-Path $kept) { Move-Item $kept $installed -Force } # a run broken off before it put the installed one back
    # The logs of the player's own session are put aside: a run writes over them (health_check.py reads them there).
    $mark = "D:\Games\Crysis-RE\logs\last_test_$(if ($Wars) { 'wars' } else { 'crysis' }).txt"
    $was = Get-Item "$mt\crymt_stats.txt" -ErrorAction SilentlyContinue
    if ($was -and (Test-Path $mark) -and [IO.File]::ReadAllText($mark).Trim() -ne "$($was.LastWriteTimeUtc.Ticks)") {
        $keep = "D:\Games\Crysis-RE\logs\sessions\$($was.LastWriteTime.ToString('yyyyMMdd_HHmm'))$(if ($Wars) { '_wars' })"
        New-Item -ItemType Directory -Force $keep | Out-Null
        foreach ($n in 'crymt_focus.txt', 'crymt_stats.txt', 'd3d10_census.txt', 'd3d12.txt', 'zpass_census.txt') { Copy-Item "$mt\$n" $keep -Force -ErrorAction SilentlyContinue }
    }
    $vars = @{CRYMT_TESTCMDSEC = '0'; CRYMT_TESTCMD = $Commands; CRYMT_USERDOCS = $testDocs}
    if (-not $Show) { $vars['CRYMT_BACKGROUND'] = '1' }
    foreach ($e in $Env.Keys) { $vars[$e] = "$($Env[$e])" }
    $a = "-dx10 -DEVMODE -crymt=$Mode"
    if ($Gi -ne '') { $a += " -crymt-gi=$Gi" }
    $a += " +r_Width $Width +r_Height $Height +r_Fullscreen 0 +map $Map +mov_NoCutscenes 1 +hud_startPaused 0 +r_vsync 0 $GameArgs"
    if (-not $Show) { $a += ' +s_SFXVolume 0 +s_MusicVolume 0 +s_DialogVolume 0' }
    $t0 = Get-Date
    $exit = 'forced'; $problem = @()
    try {
        if ($Dll) { Copy-Item $installed $kept -Force; Copy-Item $Dll $installed -Force }
        if ($Pak -and $Gi -eq '1' -and -not $Wars) { Copy-Item $Pak $testPak -Force }
        foreach ($e in $vars.Keys) { Set-Item "Env:$e" $vars[$e] }
        $id = [CryMTTest.Desk]::Start("`"$g\Bin64\Crysis.exe`" $a", "$g\Bin64", (-not $Show), [bool]$NormalPriority)
        foreach ($e in $vars.Keys) { Remove-Item "Env:$e" -ErrorAction SilentlyContinue }
        $p = Get-Process -Id $id -ErrorAction SilentlyContinue
        if ($p) {
            $null = $p.Handle
            if ($p.WaitForExit($Limit * 1000)) { $exit = $p.ExitCode } else { Stop-Process -Id $id -Force; $problem += "not done in $Limit s" }
        }
        Start-Sleep -Seconds 2
        Get-Process CryMTReport -ErrorAction SilentlyContinue | Where-Object { $_.StartTime -ge $t0 } | Stop-Process -Force
    } finally {
        foreach ($e in $vars.Keys) { Remove-Item "Env:$e" -ErrorAction SilentlyContinue }
        # The installed DLL back; its copy is removed only once it is back (2026-11-26: an editor the user opened mid-run held the
        # file, the copy failed and the old line still deleted the only copy of the installed build).
        if ($Dll -and (Test-Path $kept)) {
            try { Copy-Item $kept $installed -Force -ErrorAction Stop; Remove-Item $kept }
            catch { Write-Warning "the installed DLL could not be put back (in use?); it is kept as $kept" }
        }
        Remove-Item $testPak -Force -ErrorAction SilentlyContinue
        [CryMTTest.Desk]::Close()
    }
    $hang = 0
    if ((Test-Path $hangFile) -and (Get-Item $hangFile).Length -gt $hangFrom) {
        $s = [IO.File]::Open($hangFile, 'Open', 'Read', 'ReadWrite'); $null = $s.Seek($hangFrom, 'Begin')
        $text = (New-Object IO.StreamReader($s)).ReadToEnd(); $s.Close()
        $hang = @([regex]::Matches($text, '(?m)^\d\d:\d\d:\d\d ')).Count
        if ($Out) { New-Item -ItemType Directory -Force $Out | Out-Null; [IO.File]::WriteAllText("$Out\crymt_hang_new.txt", $text) }
    }
    $crash = @(Get-ChildItem "$g\CryMT\reports" -ErrorAction SilentlyContinue | Where-Object { $reports -notcontains $_.Name -and $_.PSIsContainer }).Count
    $touched = @(Compare-Object $userBefore (& $mine) | ForEach-Object { ($_.InputObject -split '\|')[0] } | Sort-Object -Unique)
    if ($touched.Count) { $problem += "the player's files changed: $($touched[0]) (+$($touched.Count - 1))" }
    if ($exit -ne 0) { $problem += "exit $exit" }
    if ($hang) { $problem += "$hang hang records" }
    if ($crash) { $problem += "$crash crash reports" }
    $stats = Get-Item "$mt\crymt_stats.txt" -ErrorAction SilentlyContinue
    if ($Mode -ne 'off' -and (-not $stats -or $stats.LastWriteTime -lt $t0)) { $problem += 'CryMT did not write its stats' }
    if ($stats) { [IO.File]::WriteAllText($mark, "$((Get-Item "$mt\crymt_stats.txt").LastWriteTimeUtc.Ticks)") }
    if ($Out) {
        New-Item -ItemType Directory -Force $Out | Out-Null
        foreach ($n in "$mt\crymt_focus.txt", "$mt\crymt_stats.txt", "$mt\crymt_frames.txt", "$mt\crymt_detail.txt", "$mt\d3d10_census.txt", "$mt\d3d12.txt", "$mt\zpass_census.txt", "$g\Game.log") {
            $f = Get-Item $n -ErrorAction SilentlyContinue
            if ($f -and $f.LastWriteTime -ge $t0) { Copy-Item $n "$Out\$($f.Name)" -Force }
        }
    }
    [pscustomobject]@{ExitCode = $exit; Seconds = [int]((Get-Date) - $t0).TotalSeconds; Hang = $hang; Crash = $crash; Problem = ($problem -join ', ')}
}

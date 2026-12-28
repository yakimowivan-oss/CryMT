param(
    [string]$Label = 'before',
    [string]$Only = 'all',
    [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll',
    [string]$OutRoot = 'D:\Games\Crysis-RE\logs\temporal_polish',
    [string]$DebugLayer = '0',
    [string]$PakOverride = '',
    [switch]$KeepRaw
)

$ErrorActionPreference = 'Stop'
. 'D:\Games\Crysis-RE\tools\prof\run_game.ps1'

$play = 'D:\Games\Crysis\CryMT\logs\play'
$iniPath = 'D:\Games\Crysis\CryMT\CryMT.ini'
$livePakPath = 'D:\Games\Crysis\Game\zzCryMT.pak'
$outDir = Join-Path $OutRoot $Label
New-Item -ItemType Directory -Force $outDir | Out-Null

$procs = Get-Process Crysis,CryMTLauncher,SandboxX -ErrorAction SilentlyContinue
if ($procs) { throw "Game/Launcher/SandboxX is running! Close it first." }
if (-not (Test-Path 'D:\Games\Crysis\Bin64\dbghelp.dll')) { throw "Missing D:\Games\Crysis\Bin64\dbghelp.dll!" }
if (-not (Test-Path $Dll)) { throw "Missing DLL: $Dll" }
$origPakBytes = $null
if ($PakOverride) {
    if (-not (Test-Path $PakOverride)) { throw "Missing PakOverride: $PakOverride" }
    if (Test-Path $livePakPath) { $origPakBytes = [IO.File]::ReadAllBytes($livePakPath) }
}

$onlySet = @($Only -split ',' | ForEach-Object { $_.Trim().ToLower() } | Where-Object { $_ })
function Want([string]$name) {
    return ($onlySet -contains 'all') -or ($onlySet -contains $name)
}

# Preserve CryMT.ini byte-for-byte with SHA256 verification.
$iniOrigBytes = [IO.File]::ReadAllBytes($iniPath)
$iniOrigHash = (Get-FileHash $iniPath -Algorithm SHA256).Hash
function Set-IniFpsLimit([string]$val) {
    $txt = [Text.Encoding]::UTF8.GetString($iniOrigBytes)
    if ($txt -match '(?m)^CRYMT_FPSLIMIT=\d+') {
        $newTxt = [regex]::Replace($txt, '(?m)^CRYMT_FPSLIMIT=\d+', "CRYMT_FPSLIMIT=$val")
    } else {
        $newTxt = $txt -replace '(?m)^\[Env\]\r?\n', "[Env]`r`nCRYMT_FPSLIMIT=$val`r`n"
    }
    [IO.File]::WriteAllText($iniPath, $newTxt, [Text.UTF8Encoding]::new($false))
}
function Restore-Ini {
    [IO.File]::WriteAllBytes($iniPath, $iniOrigBytes)
    $h = (Get-FileHash $iniPath -Algorithm SHA256).Hash
    if ($h -ne $iniOrigHash) { throw "CryMT.ini SHA256 mismatch after restore! $h vs $iniOrigHash" }
}

function Clean-Tag([string]$tag) {
    Get-ChildItem $play -Filter "${tag}_*" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
}

function Run-Step([string]$tag, [string]$cmd, [hashtable]$envExtra, [int]$limit = 240, [string]$fpsLimit = '60') {
    Clean-Tag $tag
    $stepOut = Join-Path $outDir $tag
    $envAll = @{
        CRYMT_CAPTURE_TAG = $tag
        CRYMT_MVSEQ = '1'
        CRYMT_MVSEQ_EXT = '1'
        CRYMT_GI_STARTTIME = '10.50'
    }
    if ($DebugLayer -eq '1') { $envAll['CRYMT_D3D12DEBUG'] = '1' }
    if ($PakOverride) {
        $envAll['CRYMT_PAK_RESTORE'] = '0'
        $envAll['CRYMT_PAK_KEEP'] = '1'
    }
    foreach ($k in $envExtra.Keys) { $envAll[$k] = $envExtra[$k] }
    $beforeKeys = @(Get-ChildItem $play -Filter 'key_*' -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
    try {
        Set-IniFpsLimit $fpsLimit
        Write-Host "`n>>> RUN [$Label/$tag] fpsLimit=$fpsLimit debug=$DebugLayer"
        $r = Invoke-GameRun -Mode 'dlaa' -Gi 1 -Map '12345' -Width 2560 -Height 1440 `
            -GameArgs '-mod MW4Test' -Commands $cmd -Out $stepOut -Env $envAll -Limit $limit -Dll $Dll
        Write-Host ("    exit={0} sec={1} hang={2} crash={3} problem={4}" -f $r.ExitCode, $r.Seconds, $r.Hang, $r.Crash, $r.Problem)
        $mvInfoNew = @(Get-ChildItem $play -Filter 'key_*_mvinfo.txt' -ErrorAction SilentlyContinue |
            Where-Object { $beforeKeys -notcontains $_.Name } | Sort-Object LastWriteTime -Descending)
        $keyTag = if ($mvInfoNew.Count -gt 0) { $mvInfoNew[0].Name -replace '_mvinfo\.txt$', '' } else { '' }
        $allKeyTags = @($mvInfoNew | ForEach-Object { $_.Name -replace '_mvinfo\.txt$', '' })
        Write-Host "    keyTag=$keyTag (count=$($allKeyTags.Count))"
        return [pscustomobject]@{ Run = $r; KeyTag = $keyTag; AllKeyTags = $allKeyTags; BeforeKeys = $beforeKeys }
    } finally {
        Restore-Ini
    }
}

function Clean-KeyTag($keyTags) {
    foreach ($kt in @($keyTags)) {
        if ($kt) {
            Get-ChildItem $play -Filter "${kt}_*" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
        }
    }
}

$summaryLines = New-Object System.Collections.Generic.List[string]
function Run-Py([string[]]$pyArgs) {
    $prevEA = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = (& python tools\prof\temporal_polish_metrics.py @pyArgs 2>&1 | ForEach-Object { "$_" }) -join "`r`n"
    } finally {
        $ErrorActionPreference = $prevEA
    }
    Write-Host $out
    $summaryLines.Add($out)
}

# Paired both-weapons Lua snippet inside a SINGLE game launch (2x fewer cold starts).
# Uses warm-up capture first so m_dumpRbPool is fully populated (0 CreateCommittedResource during measured captures).
function Get-Det1MvPairCmd([int]$fpsFrames = 16) {
    return "crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 1;cl_bob 1;r_VSync 0;sys_MaxFps 0;crymt_gictl panel 0;" +
           "e_time_of_day 10.50;cl_fov 75;" +
           "goto 123.0 112.0 0.05;crymt_wait 1;" +
           "#g_localActor.inventory:Destroy();crymt_wait 0.8;" +
           "#ItemSystem.GiveItem([[M4A1]],g_localActor.id,true);#g_localActor.actor:SelectItemByNameRemote([[M4A1]]);crymt_wait 2.5;" +
           "#g_localActor:SetAngles({x=0.04,y=0,z=0.35});crymt_wait 0.5;" +
           "crymt_capture $fpsFrames;crymt_wait 2.5;" +
           "+moveright;crymt_wait 0.25;crymt_capture $fpsFrames;crymt_wait 2.0;-moveright;crymt_wait 1.2;" +
           "#g_localActor.inventory:Destroy();crymt_wait 0.6;" +
           "#ItemSystem.GiveItem([[AK74]],g_localActor.id,true);#g_localActor.actor:SelectItemByNameRemote([[AK74]]);crymt_wait 2.5;" +
           "#g_localActor:SetAngles({x=0.04,y=0,z=0.35});crymt_wait 0.5;" +
           "+moveright;crymt_wait 0.25;crymt_capture $fpsFrames;crymt_wait 2.0;-moveright;crymt_wait 0.5;quit"
}

function Get-Det1HfPairCmd() {
    return "crymt_waitlevel;ai_SystemUpdate 0;e_particles 0;r_MotionBlur 0;c_shakeMult 1;r_VSync 0;sys_MaxFps 0;crymt_gictl panel 0;" +
           "e_time_of_day 10.50;cl_fov 75;" +
           "goto 123.0 120.0 0.05;crymt_wait 1;" +
           "#g_localActor.inventory:Destroy();crymt_wait 0.8;" +
           "#ItemSystem.GiveItem([[M4A1]],g_localActor.id,true);#g_localActor.actor:SelectItemByNameRemote([[M4A1]]);crymt_wait 3.0;" +
           "#g_localActor:SetAngles({x=0.04,y=0,z=0.35});crymt_wait 1.5;" +
           "crymt_capture 10;crymt_wait 2.5;" +
           "crymt_capture 10;crymt_wait 2.5;" +
           "#g_localActor.inventory:Destroy();crymt_wait 0.6;" +
           "#ItemSystem.GiveItem([[AK74]],g_localActor.id,true);#g_localActor.actor:SelectItemByNameRemote([[AK74]]);crymt_wait 3.0;" +
           "#g_localActor:SetAngles({x=0.04,y=0,z=0.35});crymt_wait 1.5;" +
           "crymt_capture 10;crymt_wait 2.5;quit"
}

try {
    if ($PakOverride) {
        Copy-Item $PakOverride $livePakPath -Force
        Write-Host "Using PakOverride: $PakOverride -> $livePakPath (CRYMT_PAK_RESTORE=0)"
    }
    # ---------------- DETECTOR 1: MV @ 60 FPS (both weapons in 1 launch) ----------------
    if (Want 'mv60') {
        $tag = "tp_${Label}_mv60"
        $res = Run-Step $tag (Get-Det1MvPairCmd 16) @{ CRYMT_DLSS_JITTER = '0'; CRYMT_MVSEQ = '3'; CRYMT_MVSEQ_EXT = '0' } 240 '60'
        $tagsAsc = @($res.AllKeyTags | Sort-Object)
        if ($tagsAsc.Count -ge 3) {
            Run-Py @('mv', $play, $tagsAsc[$tagsAsc.Count - 2], "${Label}_M4A1_60", '--out', $outDir)
            Run-Py @('mv', $play, $tagsAsc[$tagsAsc.Count - 1], "${Label}_AK74_60", '--out', $outDir)
        } else { Write-Host "ERROR: expected >=3 keyTags for $tag, got $($tagsAsc.Count)" }
        if (-not $KeepRaw) { Clean-Tag $tag; Clean-KeyTag $res.AllKeyTags }
    }

    # ---------------- DETECTOR 1: MV @ UNLIMITED FPS (both weapons in 1 launch) ----------------
    if (Want 'mvunlim') {
        $tag = "tp_${Label}_mvunlim"
        $res = Run-Step $tag (Get-Det1MvPairCmd 16) @{ CRYMT_DLSS_JITTER = '0'; CRYMT_MVSEQ = '3'; CRYMT_MVSEQ_EXT = '0' } 240 '0'
        $tagsAsc = @($res.AllKeyTags | Sort-Object)
        if ($tagsAsc.Count -ge 3) {
            Run-Py @('mv', $play, $tagsAsc[$tagsAsc.Count - 2], "${Label}_M4A1_unlim", '--out', $outDir)
            Run-Py @('mv', $play, $tagsAsc[$tagsAsc.Count - 1], "${Label}_AK74_unlim", '--out', $outDir)
        } else { Write-Host "ERROR: expected >=3 keyTags for $tag, got $($tagsAsc.Count)" }
        $statsF = Join-Path (Join-Path $outDir $tag) 'crymt_stats.txt'
        if (Test-Path $statsF) {
            $fLine = (Select-String -Path $statsF -Pattern 'last f ' | Select-Object -First 1).Line
            if ($fLine) { Write-Host "    $fLine"; $summaryLines.Add("[$tag] $fLine") }
        }
        if (-not $KeepRaw) { Clean-Tag $tag; Clean-KeyTag $res.AllKeyTags }
    }

    # ---------------- DETECTOR 1: HF_ratio (both weapons in 2 launches: DLAA + off) ----------------
    if (Want 'hf') {
        $tagD = "tp_${Label}_hfdlaa"
        $tagO = "tp_${Label}_hfoff"
        $resD = Run-Step $tagD (Get-Det1HfPairCmd) @{ CRYMT_DLSS_JITTER = '1' } 240 '60'
        $resO = Run-Step $tagO (Get-Det1HfPairCmd) @{ CRYMT_DLSS_JITTER = '0' } 240 '60'
        $dAsc = @($resD.AllKeyTags | Sort-Object)
        $oAsc = @($resO.AllKeyTags | Sort-Object)
        if ($dAsc.Count -ge 2 -and $oAsc.Count -ge 2) {
            Run-Py @('hf', $play, $dAsc[$dAsc.Count - 2], $oAsc[$oAsc.Count - 2], "${Label}_M4A1_hf")
            Run-Py @('hf', $play, $dAsc[$dAsc.Count - 1], $oAsc[$oAsc.Count - 1], "${Label}_AK74_hf")
        } else { Write-Host "ERROR: missing keyTags for hf (dlaa=$($dAsc.Count) off=$($oAsc.Count))" }
        if (-not $KeepRaw) { Clean-Tag $tagD; Clean-Tag $tagO; Clean-KeyTag $resD.AllKeyTags; Clean-KeyTag $resO.AllKeyTags }
    }

    # ---------------- DETECTOR 2: 3P character flicker (2A ca_NoAnim=1, 2B ca_NoAnim=0) ----------------
    if (Want 'char') {
        foreach ($modeInfo in @(
            @{ mode = 'still'; noAnim = 1; tag = "tp_${Label}_char_still" },
            @{ mode = 'idle';  noAnim = 0; tag = "tp_${Label}_char_idle" }
        )) {
            $tag = $modeInfo.tag
            $na = $modeInfo.noAnim
            # Use the level's existing Skin_MW4_T1_AR (114.8, 129.5) with explicit looping standing idle animation
            # (root strictly stationary, camera fixed 2.5m in front with c_shakeMult=0 and e_wind=0).
            $cmd = "crymt_gictl stream 0;crymt_waitlevel;ai_SystemUpdate 0;ai_IgnorePlayer 1;e_particles 0;r_MotionBlur 0;c_shakeMult 0;e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;crymt_gictl panel 0;" +
                   "e_time_of_day 10.50;cl_fov 45;#g_localActor:EnablePhysics(false);#g_localActor.inventory:Destroy();" +
                   "goto 114.80 127.00 0.05;#g_gameRules.game:MovePlayer(g_localActor.id,{x=114.80,y=127.00,z=0.05},{x=0.0,y=0,z=0.0});#g_localActor:SetAngles({x=0.0,y=0,z=0.0});" +
                   "crymt_wait 1.4;#local e=System.GetEntityByName([[Skin_MW4_T1_AR]]) if e then e:SetAngles({x=0,y=0,z=3.14159}) e:StartAnimation(0,[[combat_idle_rifle_01]],0,0.0,1.0,true) end;" +
                   "ca_NoAnim $na;crymt_wait 0.4;crymt_gictl stream 1;crymt_capture 16;crymt_wait 2.5;crymt_gictl stream 0;ca_NoAnim 0;crymt_wait 0.2;quit"
            $res = Run-Step $tag $cmd @{ CRYMT_CAPTURE_STREAM_AO = '1' } 240 '60'
            $aoRaw = Join-Path $play "${tag}_aostream.raw"
            if ($res.KeyTag) {
                Run-Py @('char', $play, $res.KeyTag, $modeInfo.mode, "${Label}_char_$($modeInfo.mode)", '--ao', $aoRaw, '--out', $outDir)
            } else { Write-Host "ERROR: no keyTag for $tag" }
            if (-not $KeepRaw) { Clean-Tag $tag; Clean-KeyTag $res.AllKeyTags }
        }
    }

    # ---------------- WORLD TURN REGRESSION + GTAO GPU MS ----------------
    if (Want 'turn') {
        $tag = "tp_${Label}_turn"
        $cmd = "crymt_waitlevel;ai_SystemUpdate 0;ai_IgnorePlayer 1;e_particles 0;r_MotionBlur 0;c_shakeMult 0;e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;crymt_gictl panel 0;" +
               "e_time_of_day 10.50;cl_fov 60;#g_localActor:EnablePhysics(false);#g_localActor.inventory:Destroy();" +
               "goto 123.0 112.0 0.05;#g_gameRules.game:MovePlayer(g_localActor.id,{x=123.0,y=112.0,z=0.05},{x=0.0,y=0,z=0.0});#g_localActor:SetAngles({x=0.0,y=0,z=0.0});" +
               "crymt_wait 2.0;" +
               "#tp_t=0 function tp_turn() tp_t=tp_t+1 local yaw=(tp_t<=12) and (tp_t*0.010) or (12*0.010) g_localActor:SetAngles({x=0.0,y=0,z=yaw}) if tp_t<30 then Script.SetTimer(1,tp_turn) end end;" +
               "#tp_turn();crymt_capture 20;crymt_wait 6;quit"
        $res = Run-Step $tag $cmd @{ CRYMT_MVSEQ = '1'; CRYMT_MVSEQ_EXT = '0'; CRYMT_DLSS_JITTER = '1'; CRYMT_MARKERS = '1'; CRYMT_GPUPASSES = '1' } 240 '60'
        if ($res.KeyTag) {
            $dlaaOut = (& python tools\prof\dlaa_seq.py $play $res.KeyTag 2>&1 | Out-String -Width 400).Trim()
            Write-Host $dlaaOut
            $summaryLines.Add("=== WORLD TURN [$Label] ===`r`n$dlaaOut")
        } else { Write-Host "ERROR: no keyTag for $tag" }
        $d12Log = Join-Path (Join-Path $outDir $tag) 'd3d12.txt'
        if (Test-Path $d12Log) {
            $gtaoLines = Select-String -Path $d12Log -Pattern 'CryMT GTAO|GPU pass|ms/frame' | Select-Object -Last 8
            foreach ($gl in $gtaoLines) { Write-Host "  GPU: $($gl.Line)"; $summaryLines.Add("GPU: $($gl.Line)") }
        }
        if (-not $KeepRaw) { Clean-Tag $tag; Clean-KeyTag $res.AllKeyTags }
    }

    # ---------------- DETECTOR 3: GTAO trails on a bright flat wall ----------------
    if (Want 'trail') {
        # Spawn concrete_wall_simple_16m_high.cgf at (110, 110, 0) facing -Y, camera at (110, 106.2, 0.2),
        # move occluder (Skin_Vanilla_NK) across x=107.8 -> 112.2 at y=109.55 (0.45m in front of wall).
        $wallSetup = "crymt_gictl stream 0;crymt_waitlevel;ai_SystemUpdate 0;ai_IgnorePlayer 1;e_particles 0;r_MotionBlur 0;c_shakeMult 0;e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;crymt_gictl panel 0;" +
                     "e_time_of_day 12.00;cl_fov 60;#g_localActor:EnablePhysics(false);#g_localActor.inventory:Destroy();" +
                     "#local w=System.SpawnEntity({class=[[BasicEntity]],position={x=110.0,y=110.0,z=0.0},name=[[TP_Wall]]}) if w then w:LoadObject(0,[[objects/library/architecture/village/wall/concrete_wall_simple_16m_high.cgf]]) w:SetAngles({x=0,y=0,z=0}) end;" +
                     "#local occ=System.GetEntityByName([[Skin_Vanilla_NK]]) if occ then occ:SetPos({x=107.5,y=109.55,z=0.0}) occ:SetAngles({x=0,y=0,z=3.14159}) end;" +
                     "goto 110.0 106.2 0.20;#g_gameRules.game:MovePlayer(g_localActor.id,{x=110.0,y=106.2,z=0.20},{x=0.0,y=0,z=0.0});#g_localActor:SetAngles({x=0.0,y=0,z=0.0});"
        $tagClean = "tp_${Label}_trail_clean"
        $tagHist = "tp_${Label}_trail_hist"
        $tagInst = "tp_${Label}_trail_inst"

        # Clean baseline wall (occluder far away)
        $cmdClean = $wallSetup +
                    "#local occ=System.GetEntityByName([[Skin_Vanilla_NK]]) if occ then occ:SetPos({x=95.0,y=109.55,z=0.0}) end;" +
                    "crymt_wait 1.5;crymt_gictl stream 1;crymt_wait 0.4;crymt_gictl stream 0;crymt_wait 0.2;quit"
        $resC = Run-Step $tagClean $cmdClean @{ CRYMT_CAPTURE_STREAM_AO = '1'; CRYMT_GI_STARTTIME = '12.00' } 240 '60'

        $sweepCmd = $wallSetup +
                    "crymt_wait 1.5;" +
                    "#tp_i=0 tp_occ=System.GetEntityByName([[Skin_Vanilla_NK]]) function tp_move() tp_i=tp_i+1 if tp_occ then tp_occ:SetPos({x=107.8+tp_i*0.14,y=109.55,z=0.0}) end if tp_i<40 then Script.SetTimer(1,tp_move) end end;" +
                    "crymt_gictl stream 1;#tp_move();crymt_capture 32;crymt_wait 3.5;crymt_gictl stream 0;crymt_wait 0.5;quit"

        $resH = Run-Step $tagHist $sweepCmd @{ CRYMT_CAPTURE_STREAM_AO = '1'; CRYMT_GI_STARTTIME = '12.00'; CRYMT_GI_GTAOHISTORY = '1' } 240 '60'
        $resI = Run-Step $tagInst $sweepCmd @{ CRYMT_CAPTURE_STREAM_AO = '1'; CRYMT_GI_STARTTIME = '12.00'; CRYMT_GI_GTAOHISTORY = '0' } 240 '60'

        $cleanAo = Join-Path $play "${tagClean}_aostream.raw"
        $histAo = Join-Path $play "${tagHist}_aostream.raw"
        $instAo = Join-Path $play "${tagInst}_aostream.raw"
        if ($resH.KeyTag) {
            $trailArgs = @('trail', $play, $resH.KeyTag, $histAo, $cleanAo, $instAo, "${Label}_trail", '--out', $outDir)
            if ($resI.KeyTag) { $trailArgs += @('--inst-tag', $resI.KeyTag) }
            Run-Py $trailArgs
        } else { Write-Host "ERROR: no keyTag for $tagHist" }
        if (-not $KeepRaw) {
            Clean-Tag $tagClean; Clean-Tag $tagHist; Clean-Tag $tagInst
            Clean-KeyTag $resC.AllKeyTags; Clean-KeyTag $resH.AllKeyTags; Clean-KeyTag $resI.AllKeyTags
        }
    }
} finally {
    if ($PakOverride -and $null -ne $origPakBytes) {
        [IO.File]::WriteAllBytes($livePakPath, $origPakBytes)
        Write-Host "Restored $livePakPath"
    }
    Restore-Ini
}

$summaryPath = Join-Path $outDir 'summary.txt'
[IO.File]::WriteAllText($summaryPath, ($summaryLines -join "`r`n`r`n"), [Text.UTF8Encoding]::new($false))
Write-Host "`nSaved summary to $summaryPath"

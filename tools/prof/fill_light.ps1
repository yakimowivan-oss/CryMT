# Fill light check (2026-11-27): village at night, a fill light (Light entity, Test.bFillLight 1) spawned in front of the
# camera; 4 frames with it, 4 without (ActivateLight 0): the light alone = on - off (tools\prof\fill_light.py).
# Hidden runs: Full with the installed pak, Full with a test pak (-Pak, make_pak.ps1), DLAA without GI.
#   powershell -File tools\prof\fill_light.ps1 [-Runs 'full,fullpak,dlaa'] [-Pak logs\pak\Game\zzCryMT.pak] [-Dll <dll>]
param([string]$Runs = 'full,fullpak,dlaa', [string]$Pak = 'D:\Games\Crysis-RE\logs\pak\Game\zzCryMT.pak', [string]$Dll = '',
      [double]$Radius = 10, [double]$Mult = 4)
. "$PSScriptRoot\run_game.ps1"
$out = 'D:\Games\Crysis-RE\logs\fill_light'
New-Item -ItemType Directory -Force $out | Out-Null
$play = 'D:\Games\Crysis\CryMT\logs\play'
$inv = [Globalization.CultureInfo]::InvariantCulture
$r = $Radius.ToString($inv); $m = $Mult.ToString($inv)
# The camera at the village stairs (tooling-notes' lamp test spot), the light 6 m ahead along the view.
$a = '{x=-0.052,y=0,z=-0.559}'
$c = "crymt_waitlevel;c_shakeMult 0;#g_localActor:EnablePhysics(false);goto 1248 1548 106;crymt_wait 1;" +
     "#g_gameRules.game:MovePlayer(g_localActor.id,{x=1248,y=1548,z=106},$a);crymt_wait 1;#g_localActor:SetAngles($a);crymt_wait 8;" +
     "#crymt_fl=System.SpawnEntity({class=[[Light]],name=[[crymt_fill]],position={x=1251.2,y=1553.1,z=106.5}}) " +
     "crymt_fl.Properties.Test.bFillLight=1 crymt_fl.Properties.Radius=$r crymt_fl.Properties.Color.fDiffuseMultiplier=$m " +
     "crymt_fl.Properties.Options.bAffectsThisAreaOnly=0 crymt_fl:OnPropertyChange();crymt_wait 4;crymt_capture 4;crymt_wait 3;" +
     "#crymt_fl:ActivateLight(0);crymt_wait 3;crymt_capture 4;crymt_wait 3;quit"
foreach ($run in ($Runs -split ',')) {
    $tag = "fl_$run"
    Remove-Item "$play\${tag}_*.ppm" -ErrorAction SilentlyContinue
    $mode = if ($run -eq 'dlaa') { @{Mode = 'dlaa'; Gi = '0'} } else { @{Mode = 'dlaa'; Gi = '1'} }
    $extra = @{}
    if ($run -eq 'fullpak') { $extra['Pak'] = $Pak }
    if ($Dll) { $extra['Dll'] = $Dll }
    $res = Invoke-GameRun @mode -Map village -Commands $c -Out "$out\$tag" -Limit 240 -Env @{CRYMT_CAPTURE_TAG = $tag; CRYMT_GI_STARTTIME = '23'} @extra
    $n = @(Get-ChildItem "$play\${tag}_*.ppm" -ErrorAction SilentlyContinue).Count
    "$tag  exit=$($res.ExitCode) $([int]$res.Seconds)s problem='$($res.Problem)' frames=$n"
}
python "$PSScriptRoot\fill_light.py" $play $out ($Runs -split ',' | ForEach-Object { "fl_$_" })

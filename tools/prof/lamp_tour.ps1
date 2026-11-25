# The densest places of lamps of the levels, still views with and without the GI, their stability (stream_report.py): a sample of rooms
# and lamp-lit places (the user, 2026-11-25). Needs level_lights.ps1's logs. About 3 minutes a level.
#   powershell -File tools\prof\lamp_tour.ps1 -Maps core,fleet [-Places 3] [-Yaws 2]
param([string[]]$Maps = @('village'), [int]$Places = 3, [int]$Yaws = 2, [string]$Dll = 'D:\Games\Crysis-RE\build\CryMT.dll', [string]$Live = 'gi=crymt_gictl gi 1|nogi=crymt_gictl gi 0', [string]$Suffix = '')
Set-Location D:\Games\Crysis-RE
$Maps = @($Maps | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$quiet = 'e_wind 0;e_vegetation_bending 0;e_vegetation_wind 0;e_time_of_day_speed 0;ai_systemupdate 0;e_particles 0'
foreach ($m in $Maps) {
    $f = $m -replace '[/ ]', '_'
    $spots = (python tools\prof\lamp_clusters.py $f $Places $Yaws 4 2>$null) -join ''
    if (-not $spots) { "$m no lamps"; continue }
    $names = ($spots -split '\|' | ForEach-Object { ($_ -split ' ')[0] }) -join ','
    $ga = @{}
    if ($m -match '^multiplayer') { $ga.GameArgs = '+sv_gamerules SinglePlayer' }
    & "$PSScriptRoot\user_bugs.ps1" @ga -Tag "tour_$f$Suffix" -Map $m -Spots $spots -Live $Live -Pre $quiet -Settle 5 -Dll $Dll -Limit 560 | Where-Object { $_ -match 'exit' } | ForEach-Object { "$m $_" }
    $vars = ($Live -split '\|' | ForEach-Object { ($_ -split '=')[0] }) -join ','
    python tools\prof\stream_report.py "logs\userbugs\tour_$f$Suffix\base" $names $vars 4
}

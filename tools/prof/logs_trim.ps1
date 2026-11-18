# Keeps the raw frame dumps (.f16 .ppm .raw .pgm .r32) of the last -Keep runs and the last -Keep RenderDoc captures
# (.rdc); a run = files written with no gap over -GapMin minutes. Pictures (.png .bmp), text and logs\mt stay.
# The user, 2026-11-18: 212 GB of old dumps had piled up; the numbers live in NOTES.md, any spot can be taken again.
# Called at the end of the capture scripts; by hand: powershell -File tools\prof\logs_trim.ps1 [-Keep 2] [-WhatIf]
param([int]$Keep = 2, [int]$GapMin = 10, [string[]]$Roots = @('D:\Games\Crysis\CryMT\logs', 'D:\Games\Crysis-RE\logs'), [switch]$WhatIf)
$all = @()
foreach ($root in $Roots) {
    if (-not (Test-Path $root)) { continue }
    $raw = @(Get-ChildItem $root -Recurse -File -Include *.f16, *.ppm, *.raw, *.pgm, *.r32 -ErrorAction SilentlyContinue |
             Where-Object { $_.FullName -notmatch '\\logs\\mt\\' } | Sort-Object LastWriteTime -Descending)
    $runs = 0
    $prev = $null
    foreach ($f in $raw) {
        if ($null -eq $prev -or ($prev - $f.LastWriteTime).TotalMinutes -gt $GapMin) { $runs++ }
        if ($runs -gt $Keep) { $all += $f }
        $prev = $f.LastWriteTime
    }
    $all += @(Get-ChildItem $root -Recurse -File -Filter *.rdc -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -Skip $Keep)
}
$bytes = ($all | Measure-Object Length -Sum).Sum
if (-not $WhatIf -and $all.Count) { $all | Remove-Item -Force -ErrorAction SilentlyContinue }
"logs_trim: {0} files, {1:N1} GB {2}" -f $all.Count, ($bytes / 1GB), $(if ($WhatIf) { 'would go (what-if)' } else { 'removed' })

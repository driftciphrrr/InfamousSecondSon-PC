# Load an old autosave to test from, then put your own save back.
#   tools\checkpoint.ps1            list the checkpoints
#   tools\checkpoint.ps1 5          load number 5 (your own save is set aside first)
#   tools\checkpoint.ps1 -MySave    put your own save back
param([int]$Number = 0, [switch]$MySave)
$ErrorActionPreference = 'Stop'
$root = Join-Path $env:LOCALAPPDATA 'InfamousSecondSon'
$title = 'CUSA00223'
$live = Join-Path $root "Saves\$title"
$library = Join-Path $root "Checkpoints\$title"
$backups = Join-Path $root 'SaveBackups'
$mine = Join-Path $backups "my-save\$title"

# Moves the live save out of the way. Nothing is ever deleted.
function Move-Live($to) {
    if (-not (Test-Path -LiteralPath $live)) { return }
    New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
    Move-Item -LiteralPath $live $to
}
function New-TestDir { Join-Path $backups ("test-{0:yyyyMMdd-HHmmss}\$title" -f (Get-Date)) }

function Get-Checkpoints {
    # Several entries hold the same newest save: keep the first of each.
    $seen = @{}
    Get-ChildItem -LiteralPath $library -Directory | Sort-Object Name | ForEach-Object {
        $new = Get-ChildItem -Path "$($_.FullName)\*\dis.dat" |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        $label = Get-Content -LiteralPath "$($_.FullName)\label.txt" -TotalCount 1
        if (-not $new) { return }
        $hash = (Get-FileHash -LiteralPath $new.FullName).Hash
        if ($seen[$hash]) { return }
        $seen[$hash] = $true
        [pscustomobject]@{ Number = $seen.Count; Mission = $label -replace '^\(Autosave\) ', ''
                           Saved = $new.LastWriteTime.ToString('dd MMM HH:mm:ss'); Path = $_.FullName }
    }
}

if (($Number -or $MySave) -and (Get-Process InfamousSecondSon* -ErrorAction SilentlyContinue)) {
    Write-Host 'Quit the game first: it would save over the files.'; exit 1
}
if ($MySave) {
    if (-not (Test-Path -LiteralPath $mine)) { Write-Host 'Your own save is already in place.'; exit }
    Move-Live (New-TestDir)
    Move-Item -LiteralPath $mine $live
    Write-Host 'Your own save is back.'
    exit
}
$list = @(Get-Checkpoints)
if (-not $Number) {
    $list | Format-Table Number, Mission, Saved -AutoSize
    if (Test-Path -LiteralPath $mine) { Write-Host 'A checkpoint is loaded. -MySave puts your own save back.' }
    exit
}
$pick = $list | Where-Object Number -eq $Number
if (-not $pick) { Write-Host "No checkpoint $Number."; exit 1 }
if (Test-Path -LiteralPath $mine) { Move-Live (New-TestDir) } else { Move-Live $mine }
# The game continues from the newest save, so the dates must survive: robocopy keeps them.
robocopy $pick.Path $live /E /COPY:DAT /DCOPY:T /XF label.txt /NFL /NDL /NJH /NJS | Out-Null
if ($LASTEXITCODE -ge 8) { Write-Host 'Copy failed. Run with -MySave to put your own save back.'; exit 1 }
Write-Host "Loaded $($pick.Mission) ($($pick.Saved)). Start the game and choose Continue."
exit 0

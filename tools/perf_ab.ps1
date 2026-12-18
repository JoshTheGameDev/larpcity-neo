# perf_ab.ps1 - run one A/B leg of Neo with a leg switch file, then report it with tools\perf_log.py.
#
#   powershell -File tools\perf_ab.ps1 -Leg reflex_on -Seconds 300
#   powershell -File tools\perf_ab.ps1 -Leg baseline -Seconds 300 -Manual
#   powershell -File tools\perf_ab.ps1 -ReportOnly           # report every collected leg
#
# How the switches are applied: launcher.ini records the Play page's last choices, FEATURES.md says
# "Neo reads the file at startup and leaves variables already set by the launcher unchanged", so we set the
# leg's variables in the environment and start LarpNeo.exe (the launcher) directly, with LARP_ cleared from
# the inherited environment first. That means: the leg file wins over bin\neo-switches.txt, the launcher wins
# over both, and bin\neo-switches.txt itself is never edited. The user's own switches file is left alone.
#
# Requires Josh's click on Play (the profile page needs a confirmation), so use -Manual: the timer starts
# when you press Enter, and the game is stopped at -Seconds.
param(
  [string]$Leg = "baseline",
  [int]$Seconds = 300,
  [string]$GameDir = "G:\Recomps\LarpNeo",
  [string]$LegsDir = "",
  [switch]$Manual,
  [switch]$ReportOnly,
  [switch]$DryRun
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if (-not $LegsDir) { $LegsDir = Join-Path $repo "config\audit" }
$out = Join-Path $repo "audit-results"
New-Item -ItemType Directory -Force -Path $out | Out-Null

function Report-Leg([string]$legName) {
  $log = Join-Path $out "$legName\play.log"
  if (Test-Path $log) { Write-Host "`n===== leg: $legName =====" -ForegroundColor Cyan; python (Join-Path $repo "tools\perf_log.py") $log }
  else { Write-Host "leg ${legName}: no ${log}" -ForegroundColor Yellow }
}

if ($ReportOnly) { Get-ChildItem $out -Directory | ForEach-Object { Report-Leg $_.Name }; return }

$legFile = Join-Path $LegsDir "$Leg.txt"
if (-not (Test-Path $legFile)) { throw "no leg file $legFile (add one: NAME=value per line)" }

# Clear inherited LARP_ variables, then set the leg's.
Get-ChildItem env: | Where-Object { $_.Name -like 'LARP_*' } | ForEach-Object { Remove-Item "env:$($_.Name)" }
foreach ($line in Get-Content $legFile -Encoding UTF8) {
  $t = $line.Trim()
  if (-not $t -or $t.StartsWith('#')) { continue }
  $k, $v = $t -split '=', 2
  Set-Item "env:$($k.Trim())" $v.Trim()
}

if ($DryRun) {
  Write-Host "leg $Leg : env that would be set over bin\neo-switches.txt:" -ForegroundColor Green
  foreach ($line in Get-Content $legFile -Encoding UTF8) {
    $t = $line.Trim()
    if (-not $t -or $t.StartsWith('#')) { continue }
    Write-Host "  $t"
  }
  Write-Host "  (game: $GameDir\LarpNeo.exe, log: $(Join-Path $GameDir 'logs\play.log'), results: $out\$Leg)"
  return
}

$legDir = Join-Path $out $Leg
New-Item -ItemType Directory -Force -Path $legDir | Out-Null
$playLog = Join-Path $GameDir "logs\play.log"
if (Test-Path $playLog) { Remove-Item $playLog -Force }

Write-Host "leg $Leg : starting $GameDir\LarpNeo.exe" -ForegroundColor Green
$p = Start-Process -FilePath (Join-Path $GameDir "LarpNeo.exe") -WorkingDirectory $GameDir -PassThru
if ($Manual) { Write-Host "Click Play, then press Enter here to start the ${Seconds}s timer." -ForegroundColor Yellow; Read-Host | Out-Null }
Start-Sleep -Seconds $Seconds

# Stop the game and its children.
Get-Process | Where-Object { $_.ProcessName -like 'LarpNeo*' } | ForEach-Object { try { $_.Kill(); $_.WaitForExit(20000) | Out-Null } catch {} }
Start-Sleep -Seconds 5
if (Test-Path $playLog) { Copy-Item $playLog (Join-Path $legDir "play.log") -Force }
Get-ChildItem (Join-Path $GameDir "logs") | ForEach-Object { Copy-Item $_.FullName $legDir -Force -ErrorAction SilentlyContinue }
Write-Host "leg $Leg collected into $legDir (pid $($p.Id))" -ForegroundColor Green
Report-Leg $Leg

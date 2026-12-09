# Overnight Reliability & Audio Glitch Soak Runner for Barber Pole (Windows)
# Examples:
#   .\scripts\run-overnight-soak.ps1 -Minutes 480
#   .\scripts\run-overnight-soak.ps1 -Minutes 5 -Decks 4 -Realtime

param(
    [double]$Minutes = 480,
    [int]$Decks = 4,
    [string]$Seed = "",
    [string]$ReportDir = "soak-reports",
    [switch]$Realtime,
    [switch]$AllowVmJitter
)

$ErrorActionPreference = "Stop"
$repoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $repoRoot

function Find-VcVars64 {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -find "VC\Auxiliary\Build\vcvars64.bat" 2>$null | Select-Object -First 1
        if ($found -and (Test-Path $found)) { return $found }
    }
    $fallback = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($fallback) { return $fallback.FullName }
    throw "Could not find Visual Studio vcvars64.bat. Install Visual Studio with 'Desktop development with C++'."
}

$soakExe = Join-Path $repoRoot "test\bp_soak.exe"
$soakSrc = Join-Path $repoRoot "test\soak.cpp"
$dspHdr  = Join-Path $repoRoot "src\barberpole_dsp.h"

$needsBuild = -not (Test-Path $soakExe)
if (-not $needsBuild) {
    $exeTime = (Get-Item $soakExe).LastWriteTimeUtc
    if ((Get-Item $soakSrc).LastWriteTimeUtc -gt $exeTime -or (Get-Item $dspHdr).LastWriteTimeUtc -gt $exeTime) {
        $needsBuild = $true
    }
}

if ($needsBuild) {
    $vcvars = Find-VcVars64
    Write-Host "Building test\bp_soak.exe..." -ForegroundColor Cyan
    $objPath = Join-Path $env:TEMP "bp_soak.obj"
    $cmd = "call `"$vcvars`" >nul && cl /nologo /O2 /W3 /EHsc /I`"$repoRoot\src`" `"$soakSrc`" /Fo`"$objPath`" /Fe:`"$soakExe`""
    & cmd /c $cmd
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$absReportDir = if ([System.IO.Path]::IsPathRooted($ReportDir)) { $ReportDir } else { Join-Path $repoRoot $ReportDir }
New-Item -ItemType Directory -Force -Path $absReportDir | Out-Null

$argsList = @("--minutes", "$Minutes", "--decks", "$Decks", "--report-dir", $absReportDir)
if ($Seed) { $argsList += @("--seed", $Seed) }
if ($Realtime) { $argsList += "--realtime" }
if ($AllowVmJitter) { $argsList += "--allow-vm-jitter" }

& $soakExe @argsList
exit $LASTEXITCODE

<#
.SYNOPSIS
    Builds Barber Pole (bp_soak.exe, plus the VirtualDJ plugin if SDK headers are present)
    and automatically arms the idle-aware soak watcher in the background.

.EXAMPLE
    .\scripts\build-and-idle-soak.ps1
    .\scripts\build-and-idle-soak.ps1 -IdleMinutes 5 -SoakMinutes 60
#>
param(
    [double]$IdleMinutes = 5.0,
    [double]$SoakMinutes = 30.0,
    [int]$Decks = 4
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
    throw "Could not find Visual Studio vcvars64.bat."
}

$vcvars = Find-VcVars64
$soakExe = Join-Path $repoRoot "test\bp_soak.exe"
$soakSrc = Join-Path $repoRoot "test\soak.cpp"
$objPath = Join-Path $env:TEMP "bp_soak.obj"

Write-Host "Building test\bp_soak.exe..." -ForegroundColor Cyan
$cmd = "call `"$vcvars`" >nul && cl /nologo /O2 /W3 /EHsc /I`"$repoRoot\src`" `"$soakSrc`" /Fo`"$objPath`" /Fe:`"$soakExe`""
& cmd /c $cmd
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ((Test-Path (Join-Path $repoRoot "SDK\vdjPlugin8.h")) -and (Test-Path (Join-Path $repoRoot "SDK\vdjDsp8.h"))) {
    Write-Host "VirtualDJ SDK headers found — building BarberPole.dll (x64 Release)..." -ForegroundColor Cyan
    $cmakeCmd = "call `"$vcvars`" >nul && cmake -S `"$repoRoot`" -B `"$repoRoot\build`" -A x64 && cmake --build `"$repoRoot\build`" --config Release"
    & cmd /c $cmakeCmd
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    Write-Host "SDK headers not present in SDK\ — skipping BarberPole.dll build (bp_soak.exe is ready)." -ForegroundColor Yellow
}

$idleScript = Join-Path $PSScriptRoot "run-idle-soak.ps1"
$watcherArgs = @(
    "-NoProfile", "-WindowStyle", "Hidden", "-File", $idleScript,
    "-IdleMinutes", "$IdleMinutes",
    "-SoakMinutes", "$SoakMinutes",
    "-Decks", "$Decks"
)

$shell = if (Get-Command pwsh -ErrorAction SilentlyContinue) { "pwsh" } else { "powershell" }
Write-Host "Arming background idle soak watcher (starts after $IdleMinutes min idle, pauses immediately on mouse/keyboard activity)..." -ForegroundColor Green
Start-Process -FilePath $shell -ArgumentList $watcherArgs -WindowStyle Hidden

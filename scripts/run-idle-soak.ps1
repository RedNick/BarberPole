<#
.SYNOPSIS
    Idle-aware background soak runner for Barber Pole (Windows).

.DESCRIPTION
    Waits until the computer has been idle (no keyboard/mouse input via GetLastInputInfo)
    for `-IdleMinutes`, then runs `test\bp_soak.exe` at BelowNormal CPU priority.
    If you start using your computer while the soak is running, it stops `bp_soak`
    immediately so your PC stays 100% responsive, and waits for the next idle window.
    Replaces any previously queued idle-soak watcher automatically.

.EXAMPLE
    .\scripts\run-idle-soak.ps1 -IdleMinutes 5 -SoakMinutes 30
    .\scripts\run-idle-soak.ps1 -IdleMinutes 10 -SoakMinutes 480
#>
param(
    [double]$IdleMinutes = 5.0,
    [double]$SoakMinutes = 30.0,
    [int]$Decks = 4,
    [string]$ReportDir = "soak-reports"
)

$ErrorActionPreference = "Stop"
$repoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $repoRoot

$absReportDir = if ([System.IO.Path]::IsPathRooted($ReportDir)) { $ReportDir } else { Join-Path $repoRoot $ReportDir }
New-Item -ItemType Directory -Force -Path $absReportDir | Out-Null
$pidFile = Join-Path $absReportDir "idle-soak.pid"
$logFile = Join-Path $absReportDir "idle-soak.log"

# Replace any earlier queued watcher
if (Test-Path $pidFile) {
    $oldPid = (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($oldPid -and ($oldPid -as [int]) -and ($oldPid -as [int]) -ne $PID) {
        Stop-Process -Id ([int]$oldPid) -Force -ErrorAction SilentlyContinue
    }
}
Set-Content -Path $pidFile -Value "$PID"

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class IdleTimer {
    [StructLayout(LayoutKind.Sequential)]
    struct LASTINPUTINFO {
        public uint cbSize;
        public uint dwTime;
    }
    [DllImport("user32.dll")]
    static extern bool GetLastInputInfo(ref LASTINPUTINFO plii);

    public static double GetIdleSeconds() {
        LASTINPUTINFO lii = new LASTINPUTINFO();
        lii.cbSize = (uint)Marshal.SizeOf(typeof(LASTINPUTINFO));
        if (!GetLastInputInfo(ref lii)) return 0.0;
        uint elapsedMs = unchecked((uint)Environment.TickCount - lii.dwTime);
        return elapsedMs / 1000.0;
    }
}
"@

function Write-Log([string]$msg) {
    $line = "[$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')] $msg"
    Add-Content -Path $logFile -Value $line
    Write-Host $line
}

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
    Write-Log "Building test\bp_soak.exe..."
    $objPath = Join-Path $env:TEMP "bp_soak.obj"
    $cmd = "call `"$vcvars`" >nul && cl /nologo /O2 /W3 /EHsc /I`"$repoRoot\src`" `"$soakSrc`" /Fo`"$objPath`" /Fe:`"$soakExe`""
    & cmd /c $cmd
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$idleThresholdSecs = [Math]::Max(30.0, $IdleMinutes * 60.0)
Write-Log "Idle soak watcher armed (PID=$PID): waiting for $IdleMinutes min idle before running $SoakMinutes min soak."

$completed = $false
while (-not $completed) {
    while ([IdleTimer]::GetIdleSeconds() -lt $idleThresholdSecs) {
        Start-Sleep -Seconds 5
    }

    Write-Log "Computer idle ($([Math]::Round([IdleTimer]::GetIdleSeconds()))s). Starting bp_soak ($SoakMinutes min, $Decks decks) at BelowNormal priority..."
    $soakArgs = @("--minutes", "$SoakMinutes", "--decks", "$Decks", "--report-dir", $absReportDir)

    $proc = Start-Process -FilePath $soakExe -ArgumentList $soakArgs -NoNewWindow -PassThru
    try {
        $proc.PriorityClass = [System.Diagnostics.ProcessPriorityClass]::BelowNormal
    } catch {}

    $interrupted = $false
    while (-not $proc.HasExited) {
        Start-Sleep -Seconds 2
        if ([IdleTimer]::GetIdleSeconds() -lt 5.0) {
            Write-Log "User activity detected — stopping bp_soak immediately and waiting for next idle window."
            try { $proc.Kill() } catch {}
            $interrupted = $true
            break
        }
    }

    if (-not $interrupted) {
        $proc.WaitForExit()
        Write-Log "bp_soak finished with exit code $($proc.ExitCode). Report: $absReportDir\soak-report-latest.md"
        $completed = $true
    }
}

Remove-Item -Path $pidFile -ErrorAction SilentlyContinue

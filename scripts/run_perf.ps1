<#
.SYNOPSIS
    Runs Midori's realtime benchmark and captures a timestamped .tracy file with tracy-capture.

.PARAMETER TracyCapture
    Path to tracy-capture.exe.
.PARAMETER OutDir
    Output folder for the .tracy file (default: build/perf).
.PARAMETER Config
    Build configuration (default: Release).
.PARAMETER BuildDir
    CMake build directory (default: build).
.PARAMETER ExePath
    Optional explicit path to a midori.exe binary (overrides BuildDir/Config).
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$TracyCapture,
    [string]$OutDir = "build/perf",
    [string]$Config = "Release",
    [string]$BuildDir = "build",
    [string]$ExePath = ""
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$OutPath = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RepoRoot $OutDir }
$BuildPath = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $RepoRoot $BuildDir }
New-Item -ItemType Directory -Force -Path $OutPath | Out-Null

$MidoriExe = if (-not [string]::IsNullOrWhiteSpace($ExePath)) {
    if ([System.IO.Path]::IsPathRooted($ExePath)) { $ExePath } else { Join-Path $RepoRoot $ExePath }
} else {
    Join-Path $BuildPath "bin/$Config/midori.exe"
}
if (-not (Test-Path $MidoriExe)) {
    throw "midori.exe not found at $MidoriExe. Build $Config first or pass -ExePath."
}
if (-not (Test-Path $TracyCapture)) {
    throw "tracy-capture not found at $TracyCapture."
}

$Version = "0.0.0"
$VersionHeader = Join-Path $BuildPath "generated/midori/version.h"
if (Test-Path $VersionHeader) {
    $content = Get-Content -Path $VersionHeader -Raw
    if ($content -match 'MIDORI_VERSION_STRING\s+"([^"]+)"') {
        $Version = $Matches[1]
    }
}

$Timestamp = Get-Date -Format "yyyy-MM-dd-HH-mm-ss"
$ConfigLower = $Config.ToLowerInvariant()
$TraceName = "$Timestamp-midori-v$Version-msvc-x64-$ConfigLower.tracy"
$TraceFile = Join-Path $OutPath $TraceName

Write-Host "Starting tracy-capture -> $TraceFile"
$CaptureProc = Start-Process -FilePath $TracyCapture `
    -ArgumentList "-o", "`"$TraceFile`"", "-f", "-a", "127.0.0.1" `
    -PassThru -NoNewWindow
Start-Sleep -Milliseconds 500

Write-Host "Running Midori benchmark..."
$MidoriProc = Start-Process -FilePath $MidoriExe `
    -ArgumentList "--benchmark", "--benchmark-exit", "--benchmark-wait-tracy" `
    -Wait -PassThru

if (-not $CaptureProc.WaitForExit(30000)) {
    Stop-Process -Id $CaptureProc.Id -Force -ErrorAction SilentlyContinue
}

if ($MidoriProc.ExitCode -ne 0) {
    throw "Midori benchmark exited with code $($MidoriProc.ExitCode)"
}

Write-Host "Saved trace: $TraceFile"

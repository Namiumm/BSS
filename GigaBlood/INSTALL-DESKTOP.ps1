<#
.SYNOPSIS
    Installs GIGA-BLOOD v3.5 (Giga.exe, GigaUI.exe, dripping-blood Gigachad icon)
    into C:\Program Files\Giga, preserving any existing Rust binaries as backups.
#>
param(
    [string]$InstallDir = "C:\Program Files\Giga",
    [switch]$NoLaunch
)

$ErrorActionPreference = 'Stop'

# Self-elevate via UAC if not running as Administrator
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-InstallDir", "`"$InstallDir`"")
    if ($NoLaunch) { $argList += "-NoLaunch" }
    Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait
    exit $LASTEXITCODE
}

$root = $PSScriptRoot
$binDir = Join-Path $root "dist"
$assetDir = Join-Path $root "assets"
$gigaExe = Join-Path $binDir "Giga.exe"
$uiExe = Join-Path $binDir "GigaUI.exe"
$icoFile = Join-Path $assetDir "giga.ico"

if (-not (Test-Path $gigaExe) -or -not (Test-Path $uiExe)) {
    throw "Prebuilt binaries not found in $binDir. Run .\BUILD-FROM-SOURCE.ps1 first."
}

New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null

Write-Host "Stopping running Giga / GigaUI processes..." -ForegroundColor Cyan
Get-Process Giga, GigaUI -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500

if ((Test-Path "$InstallDir\Giga.exe") -and -not (Test-Path "$InstallDir\Giga.rust.bak.exe")) {
    Copy-Item "$InstallDir\Giga.exe" "$InstallDir\Giga.rust.bak.exe" -Force
}
if ((Test-Path "$InstallDir\GigaUI.exe") -and -not (Test-Path "$InstallDir\GigaUI.rust.bak.exe")) {
    Copy-Item "$InstallDir\GigaUI.exe" "$InstallDir\GigaUI.rust.bak.exe" -Force
}
if ((Test-Path "$InstallDir\giga.ico") -and -not (Test-Path "$InstallDir\giga.orig.bak.ico")) {
    Copy-Item "$InstallDir\giga.ico" "$InstallDir\giga.orig.bak.ico" -Force
}

Copy-Item $gigaExe "$InstallDir\Giga.exe" -Force
Copy-Item $uiExe "$InstallDir\GigaUI.exe" -Force
if (Test-Path $icoFile) {
    Copy-Item $icoFile "$InstallDir\giga.ico" -Force
    Copy-Item $icoFile "$InstallDir\app.ico" -Force
}

# Copy bundled engine/runtime DLLs if present in .\runtime and not already installed
$runtimeDir = Join-Path $root "runtime"
if (Test-Path $runtimeDir) {
    Get-ChildItem $runtimeDir -File | ForEach-Object {
        $dst = Join-Path $InstallDir $_.Name
        if (-not (Test-Path $dst)) {
            Copy-Item $_.FullName $dst -Force
        }
    }
}

# Ensure Windows Startup points to Giga.exe (never GigaUI.exe)
Set-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "Giga" -Value "`"$InstallDir\Giga.exe`" --minimized"

Write-Host "Installed GIGA-BLOOD v3.5 to $InstallDir" -ForegroundColor Green

if (-not $NoLaunch) {
    Start-Process -FilePath "$InstallDir\Giga.exe" -ArgumentList "--minimized" -WorkingDirectory $InstallDir
    Start-Sleep -Milliseconds 1200
    Start-Process -FilePath "$InstallDir\GigaUI.exe" -WorkingDirectory $InstallDir
    Write-Host "Launched Giga.exe daemon + GigaUI.exe!" -ForegroundColor Red
}

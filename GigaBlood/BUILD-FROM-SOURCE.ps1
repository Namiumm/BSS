<#
.SYNOPSIS
    Builds GIGA-BLOOD v4.0.3 (100% Pure-Blood, zero engine DLLs) with AVX2/FMA + LTO Full,
    runs check/lint/test (52 tests), embeds the dripping-blood Gigachad PE icon, and patches GUI subsystem.
#>
param(
    [string]$TargetCpu = "x86-64-v3"
)

$ErrorActionPreference = 'Stop'
$env:PATH = "$env:LOCALAPPDATA\Programs\Blood\bin;$env:USERPROFILE\.blood\bin;C:\Program Files\LLVM\bin;$env:LOCALAPPDATA\Programs\LLVM\bin;$env:PATH"
$env:BLOOD_CPU = $TargetCpu
Set-Location $PSScriptRoot

New-Item -ItemType Directory -Force -Path ".\dist" | Out-Null

blood check --all-errors
if ($LASTEXITCODE -ne 0) { throw "blood check failed" }

blood lint
if ($LASTEXITCODE -ne 0) { throw "blood lint failed" }

blood test
if ($LASTEXITCODE -ne 0) { throw "blood test failed" }

blood build apps/giga --release --opt 3 --lto full -o dist\Giga.exe
if ($LASTEXITCODE -ne 0) { throw "blood build apps/giga failed" }

blood build apps/gigaui --release --opt 3 --lto full -o dist\GigaUI.exe
if ($LASTEXITCODE -ne 0) { throw "blood build apps/gigaui failed" }

.\embed-icon.ps1 -ExePath "$PWD\dist\Giga.exe" -IcoPath "$PWD\assets\giga.ico"
.\embed-icon.ps1 -ExePath "$PWD\dist\GigaUI.exe" -IcoPath "$PWD\assets\giga.ico"

Write-Host "Built & icon-embedded GIGA-BLOOD v4.0.3 in .\dist (CPU=$TargetCpu)" -ForegroundColor Green

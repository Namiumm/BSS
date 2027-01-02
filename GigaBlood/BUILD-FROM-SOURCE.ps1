<#
.SYNOPSIS
    Builds GIGA-BLOOD v3.5 from Blood source with native CPU AVX2/FMA + LTO Full,
    runs check/lint/test, and embeds the dripping-blood Gigachad PE icon.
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

.\embed-icon.ps1 -ExePath "$PWD\dist\Giga.exe" -IcoPath "$PWD\assets\giga.ico" -SetGuiSubsystem
.\embed-icon.ps1 -ExePath "$PWD\dist\GigaUI.exe" -IcoPath "$PWD\assets\giga.ico" -SetGuiSubsystem
Copy-Item -Force "$PWD\assets\giga.ico" "$PWD\dist\giga.ico"

# Stage VST3 host, VST3 scanner, and DeepFilterNet 3 DLLs if built in parent repo
$repoRoot = Split-Path -Parent $PSScriptRoot
foreach ($pair in @(
    @((Join-Path $repoRoot "BssAudioEngine\build\Release\BssVstHost.dll"), "BssVstHost.dll"),
    @((Join-Path $repoRoot "BssAudioEngine\build\Release\BssVstScanner.exe"), "BssVstScanner.exe"),
    @((Join-Path $repoRoot "BssDeepFilter\target\release\bss_deepfilter.dll"), "bss_deepfilter.dll")
)) {
    if (Test-Path $pair[0]) {
        Copy-Item -Force $pair[0] (Join-Path "$PWD\dist" $pair[1])
    }
}

Write-Host "Built & icon-embedded GIGA-BLOOD v3.5 in .\dist (CPU=$TargetCpu)" -ForegroundColor Green

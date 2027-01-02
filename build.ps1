param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [string]$TargetCpu = "x86-64-v3",
    [switch]$RunTests,
    [switch]$BuildNativeDrivers,
    [switch]$BuildLegacyRust
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$env:PATH = "$env:LOCALAPPDATA\Programs\Blood\bin;$env:USERPROFILE\.blood\bin;$env:USERPROFILE\.cargo\bin;C:\Program Files\LLVM\bin;$env:LOCALAPPDATA\Programs\LLVM\bin;$env:PATH"

$gigaDir = Join-Path $root "GigaBlood"
$gigaDist = Join-Path $gigaDir "dist"
New-Item -ItemType Directory -Force -Path $gigaDist | Out-Null

Write-Host "==> Building GIGA-BLOOD Mainline (Blood v0.0.30, cpu=$TargetCpu)..." -ForegroundColor Cyan
Push-Location $gigaDir
try {
    $prevBloodCpu = $env:BLOOD_CPU
    $env:BLOOD_CPU = $TargetCpu

    blood check --all-errors
    if ($LASTEXITCODE -ne 0) { throw "blood check failed" }

    blood lint
    if ($LASTEXITCODE -ne 0) { throw "blood lint failed" }

    if ($RunTests) {
        Write-Host "==> Running full Pure-Blood Audio Engine, DSP, Soundboard, Mixer & UI test suite..." -ForegroundColor Cyan
        blood test
        if ($LASTEXITCODE -ne 0) { throw "blood test failed" }
    }

    if ($Configuration -eq "Release") {
        blood build apps/giga --release --opt 3 --lto full -o dist\Giga.exe
        if ($LASTEXITCODE -ne 0) { throw "blood build apps/giga failed" }
        blood build apps/gigaui --release --opt 3 --lto full -o dist\GigaUI.exe
        if ($LASTEXITCODE -ne 0) { throw "blood build apps/gigaui failed" }
    } else {
        blood build apps/giga -o dist\Giga.exe
        if ($LASTEXITCODE -ne 0) { throw "blood build apps/giga failed" }
        blood build apps/gigaui -o dist\GigaUI.exe
        if ($LASTEXITCODE -ne 0) { throw "blood build apps/gigaui failed" }
    }

    & (Join-Path $gigaDir "embed-icon.ps1") -ExePath (Join-Path $gigaDist "Giga.exe") -IcoPath (Join-Path $gigaDir "assets\giga.ico") -SetGuiSubsystem
    & (Join-Path $gigaDir "embed-icon.ps1") -ExePath (Join-Path $gigaDist "GigaUI.exe") -IcoPath (Join-Path $gigaDir "assets\giga.ico") -SetGuiSubsystem

    $env:BLOOD_CPU = $prevBloodCpu
} finally {
    Pop-Location
}

Copy-Item -Force (Join-Path $gigaDir "assets\giga.ico") (Join-Path $gigaDist "giga.ico")

# Optional or missing native plugin host / neural denoiser DLLs (VST3 + DeepFilterNet 3)
$engSrc = Join-Path $root "BssAudioEngine"
$engBld = Join-Path $engSrc "build"
$cfgLower = $Configuration.ToLower()
$dfDll = Join-Path $root "BssDeepFilter\target\$cfgLower\bss_deepfilter.dll"
$vstHostDll = Join-Path $engBld "$Configuration\BssVstHost.dll"
$vstScannerExe = Join-Path $engBld "$Configuration\BssVstScanner.exe"

if ($BuildNativeDrivers -or !(Test-Path $vstHostDll) -or !(Test-Path $vstScannerExe)) {
    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
    if (-not $cmake) {
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        if (Test-Path $vswhere) {
            $vsPath = & $vswhere -latest -products * -property installationPath
            $cand = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
            if (Test-Path $cand) { $cmake = $cand }
        }
    }
    if (-not $cmake) { throw "CMake not found for native VST3 host build." }

    if ($BuildNativeDrivers -or !(Test-Path $dfDll)) {
        Write-Host "==> Building BssDeepFilter DLL (cpu=$TargetCpu)..." -ForegroundColor Yellow
        Push-Location (Join-Path $root "BssDeepFilter")
        try {
            $prevFlags = $env:RUSTFLAGS
            $env:RUSTFLAGS = "-C target-cpu=$TargetCpu"
            if ($Configuration -eq "Release") { cargo build --release } else { cargo build }
            $env:RUSTFLAGS = $prevFlags
            if ($LASTEXITCODE -ne 0) { throw "BssDeepFilter build failed" }
        } finally {
            Pop-Location
        }
    }

    Write-Host "==> Building BssVstHost.dll & BssVstScanner.exe ($Configuration x64)..." -ForegroundColor Yellow
    if (-not (Test-Path (Join-Path $engBld "CMakeCache.txt"))) {
        & $cmake -S $engSrc -B $engBld -A x64
        if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
    }
    & $cmake --build $engBld --config $Configuration --target BssVstHost BssVstScanner --parallel
    if ($LASTEXITCODE -ne 0) { throw "BssVstHost/BssVstScanner build failed" }
}

# Stage native VST3 host, out-of-process VST3 scanner, and DeepFilterNet 3 DLL alongside Giga.exe
foreach ($pair in @(
    @($vstHostDll, "BssVstHost.dll"),
    @($vstScannerExe, "BssVstScanner.exe"),
    @($dfDll, "bss_deepfilter.dll")
)) {
    if (Test-Path $pair[0]) {
        Copy-Item -Force $pair[0] (Join-Path $gigaDist $pair[1])
    }
}

if ($BuildLegacyRust) {
    Write-Host "==> [Optional] Building legacy Rust client (BssRust)..." -ForegroundColor Yellow
    Push-Location (Join-Path $root "BssRust")
    try {
        if ($Configuration -eq "Release") { cargo build --release } else { cargo build }
        if ($LASTEXITCODE -ne 0) { throw "Legacy BssRust build failed" }
    } finally {
        Pop-Location
    }
}

Write-Host "`nBuild succeeded! 100% Blood Mainline GIGA-BLOOD executables:" -ForegroundColor Green
Write-Host "  Daemon / Tray / CLI : $(Join-Path $gigaDist 'Giga.exe')"
Write-Host "  GPU Mixer UI        : $(Join-Path $gigaDist 'GigaUI.exe')"

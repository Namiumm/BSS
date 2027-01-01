param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [string]$TargetCpu = "x86-64-v3",
    [switch]$RunTests,
    [switch]$BuildLegacyRust
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$env:PATH = "$env:LOCALAPPDATA\Programs\Blood\bin;$env:USERPROFILE\.blood\bin;$env:USERPROFILE\.cargo\bin;C:\Program Files\LLVM\bin;$env:LOCALAPPDATA\Programs\LLVM\bin;$env:PATH"

# Locate CMake (PATH or Visual Studio installation)
$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -property installationPath
        $cand = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        if (Test-Path $cand) { $cmake = $cand }
    }
}
if (-not $cmake) { throw "CMake not found. Install CMake or Visual Studio C++ CMake tools." }

Write-Host "==> 1/3 Building AVX2+FMA DeepFilterNet 3 DLL (BssDeepFilter, cpu=$TargetCpu)..." -ForegroundColor Cyan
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

Write-Host "==> 2/3 Building native C++20 BssAudioEngine ($Configuration x64)..." -ForegroundColor Cyan
$engSrc = Join-Path $root "BssAudioEngine"
$engBld = Join-Path $engSrc "build"
if (-not (Test-Path (Join-Path $engBld "CMakeCache.txt"))) {
    & $cmake -S $engSrc -B $engBld -A x64
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
}
& $cmake --build $engBld --config $Configuration --parallel
if ($LASTEXITCODE -ne 0) { throw "BssAudioEngine build failed" }

$cfgLower = $Configuration.ToLower()
$dfDll = Join-Path $root "BssDeepFilter\target\$cfgLower\bss_deepfilter.dll"

if ($RunTests) {
    Write-Host "==> Running all C++ DSP & Audio Engine unit tests..." -ForegroundColor Cyan
    Copy-Item -Force $dfDll (Join-Path $engBld "$Configuration\bss_deepfilter.dll")
    & (Join-Path $engBld "$Configuration\BssEngineTests.exe")
    if ($LASTEXITCODE -ne 0) { throw "C++ unit tests failed" }
}

Write-Host "==> 3/3 Building GIGA-BLOOD mainline daemon & GPU UI (Blood v0.0.28, cpu=$TargetCpu)..." -ForegroundColor Cyan
$gigaDir = Join-Path $root "GigaBlood"
$gigaDist = Join-Path $gigaDir "dist"
New-Item -ItemType Directory -Force -Path $gigaDist | Out-Null

Push-Location $gigaDir
try {
    $prevBloodCpu = $env:BLOOD_CPU
    $env:BLOOD_CPU = $TargetCpu

    blood check --all-errors
    if ($LASTEXITCODE -ne 0) { throw "blood check failed" }

    blood lint
    if ($LASTEXITCODE -ne 0) { throw "blood lint failed" }

    if ($RunTests) {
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

    & (Join-Path $gigaDir "embed-icon.ps1") -ExePath (Join-Path $gigaDist "Giga.exe") -IcoPath (Join-Path $gigaDir "assets\giga.ico")
    & (Join-Path $gigaDir "embed-icon.ps1") -ExePath (Join-Path $gigaDist "GigaUI.exe") -IcoPath (Join-Path $gigaDir "assets\giga.ico")

    $env:BLOOD_CPU = $prevBloodCpu
} finally {
    Pop-Location
}

# Stage runtime engine DLLs alongside Giga.exe & GigaUI.exe for immediate launch
Copy-Item -Force (Join-Path $engBld "$Configuration\BssAudioEngine.dll") (Join-Path $gigaDist "BssAudioEngine.dll")
Copy-Item -Force (Join-Path $engBld "$Configuration\BssVstScanner.exe") (Join-Path $gigaDist "BssVstScanner.exe")
Copy-Item -Force $dfDll (Join-Path $gigaDist "bss_deepfilter.dll")
Copy-Item -Force (Join-Path $gigaDir "assets\giga.ico") (Join-Path $gigaDist "giga.ico")

if ($BuildLegacyRust) {
    Write-Host "==> [Optional] Building legacy Rust client (BssRust)..." -ForegroundColor Yellow
    Push-Location (Join-Path $root "BssRust")
    try {
        if ($Configuration -eq "Release") { cargo build --release } else { cargo build }
        if ($LASTEXITCODE -ne 0) { throw "Legacy BssRust build failed" }
    } finally {
        Pop-Location
    }
    $outDir = Join-Path $root "BssRust\target\$cfgLower"
    Copy-Item -Force (Join-Path $engBld "$Configuration\BssAudioEngine.dll") (Join-Path $outDir "BssAudioEngine.dll")
    Copy-Item -Force (Join-Path $engBld "$Configuration\BssVstScanner.exe") (Join-Path $outDir "BssVstScanner.exe")
    Copy-Item -Force $dfDll (Join-Path $outDir "bss_deepfilter.dll")
}

Write-Host "`nBuild succeeded! Mainline GIGA-BLOOD executables:" -ForegroundColor Green
Write-Host "  Daemon / CLI : $(Join-Path $gigaDist 'Giga.exe')"
Write-Host "  GPU Mixer UI : $(Join-Path $gigaDist 'GigaUI.exe')"

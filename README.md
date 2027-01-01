<img src="assets/app_icon.png" width="64" height="64" alt="Bettter Sound System — GIGA-BLOOD">

# Bettter Sound System (BSS) — GIGA-BLOOD Mainline (v3.5)

A lightweight, ultra-low-latency, native Windows audio channel mixer, virtual audio router, and studio DSP rack inspired by the matrix workflow of Elgato Wave Link — powered by **GIGA-BLOOD** (native zero-GC [Blood](https://github.com/anomalyco/blood) `v0.0.28` daemon + Direct3D 12/DirectWrite GPU UI) and the AVX2/FMA C++20 `BssAudioEngine` + DeepFilterNet 3 core.

- **2.00 ms engine quantum (`96 frames @ 48 kHz`, −80% vs 10 ms)** · **`0 XRuns`** under 100% 8-core CPU saturation
- **7.1 MB daemon RAM · 0.0% idle CPU · 0.77% peak engine CPU · 15.1 µs binary soundboard IPC · 32.9 µs binary fader IPC**
- **100% drop-in compatible** with existing `%APPDATA%\BettterSoundSystem\config.json`, `BssAudioEngine.dll`, `\\.\pipe\GigaAudioIPC_v1`, and **GigaDeck** Stream Deck Plus.

## Why GIGA-BLOOD Is the New Mainline

| Metric | Legacy `BssRust` (v2.0.26) | **GIGA-BLOOD Mainline (v3.5)** | Delta |
|---|---|---|---|
| Audio Engine Quantum (`48 kHz`) | `10.00 ms` (`480 fr`) | **`2.00 ms`** (`96 fr`) | **−80.0%** |
| Control-to-Output Reaction (IPC + Quantum + Smoother + Wake) | `23.30 ms` | **`4.56 ms`** | **−80.4%** |
| Wired Output Pipeline (`IAudioClient3` WaveRT / USB DAC) | `34.00 ms` | **`6.50 ms`** | **−80.9%** |
| Virtual USB Mic Output (Discord / OBS Feed) | `42.00 ms` | **`10.00 ms` avg** | **−76.2%** |
| Gain / Mute / Route Smoother (95% Step Settle) | `7.80 ms` | **`2.48 ms`** | **−68.2%** |
| Soundboard / Fader IPC Latency | `~450 µs` JSON | **`15.1 µs` / `32.9 µs` binary** | **−93% to −97%** |
| GPU VU Meter Update (`LiveBox`) | Full frame rebuild | **`1.18 µs` GPU quad patch** (`0` allocs) | **−99.6%** |
| Background Daemon Footprint | `~120 MB` monolithic | **`7.1 MB` RAM · `0.0%` idle CPU** | **−94% RAM** |

## Architecture

- **`GigaBlood/` (Mainline — Blood `v0.0.28`):**
  - `apps/giga` (`Giga.exe`): Headless `HIGH_PRIORITY_CLASS` background audio daemon (System Tray, Global Hotkeys, Smart Switch failover, debounced 400 ms config flush, concurrent Named Pipe IPC with direct in-pipe binary control fast-paths) + full CLI (`status`, `devices`, `sessions`, `channels`, `mixes`, `mute`, `vol`, `sound`, `reload`, `stop`, `ui`, `bench`).
  - `apps/gigaui` (`GigaUI.exe`): Native Direct3D 12 + DirectWrite GPU desktop mixer with direct GPU `LiveBox` VU patching, zero-redraw adaptive polling (`50 ms` active → `250 ms` silent → `500 ms` Settings → `1500 ms` minimized), Soundboard Studio + Pop-Out Adjustments window, Audio Flow graph, and FX Rack.
  - `pkg/core`, `pkg/model`, `pkg/bridge`: Zero-alloc AVX2/FMA Blood DSP kernels (`@budget(max_heap_allocs: 0)`), PascalCase `config.json` model & sanitizer, and lean zero-dependency C11 Win32/FFI bridge.
- **`BssAudioEngine/` (C++20 AVX2/FMA Real-Time Engine):**
  - **`IAudioClient3` + `AUDCLNT_STREAMOPTIONS_RAW` + `dataEvent_` Wakeup**: Bypasses Windows OEM APO DSP latency, uses minimum hardware WaveRT periods, and wakes the render thread in `<50 µs` on every 2.0 ms mixer push.
  - **2.0 ms (`96-frame`) Quantum + Sub-15 µs Hybrid Pacing**: Block-rate-normalized meter ballistics and FX tails, `3.1×` faster smoother (`kSmoothCoeff = 0.025`), lock-free `getTelemetry()`, and hybrid waitable-timer + `_mm_pause()` spin during active audio (zero spin at idle).
  - **Anti-Static ASRC + Pro Studio DSP**: Preserves all `v2.0.24–v2.0.26` fixes — 4-wide AVX2 diagonal-wavefront 64-bit 8-band EQ, 64-band RTA, Broadcast Compressor, Split-Band De-Esser, 1.5 ms Lookahead Clipguard Limiter, crash-isolated VST3 hosting (`BssVstScanner.exe`), and unified MMCSS min-heap USB/IP virtual outputs & unlimited virtual microphones.
- **`BssDeepFilter/` (Rust AVX2+FMA DeepFilterNet 3 DLL):**
  - Full-band 48 kHz two-stage neural voice isolation with stationary-noise spectral wake gate, clean-voice unity preservation, and RNNoise 0.2 instant warmup bridge.
- **`BssRust/` (Legacy Reference):**
  - Preserved in-tree for reference or optional builds via `.\build.ps1 -BuildLegacyRust`.

## Building from Source

Requires Windows 10/11 x64, [Blood](https://github.com/anomalyco/blood) (`v0.0.28+`) + LLVM/Clang, Visual Studio 2022/2026 (Desktop C++ + Windows 11 SDK + CMake), and [Rustup](https://rustup.rs/) (`stable-x86_64-pc-windows-msvc`, for `BssDeepFilter`).

```powershell
# Build DeepFilterNet 3 DLL + C++20 Engine + GIGA-BLOOD Mainline (and run all 26 C++ + 22 Blood tests)
.\build.ps1 -Configuration Release -RunTests

# Run daemon + GPU UI
.\GigaBlood\dist\Giga.exe --minimized
.\GigaBlood\dist\GigaUI.exe
```

To package the standalone `.msi` installer (requires [WiX Toolset v5](https://wixtoolset.org/)):

```powershell
.\installer\build_msi.ps1
```

## Third-Party Components

- **Blood (`anomalyco/blood`)** — Zero-GC native systems & GPU UI language powering `Giga.exe` and `GigaUI.exe`.
- **DeepFilterNet 3 / libDF** (MIT / Apache-2.0, Hendrik Schröter) — 48 kHz real-time neural voice isolation.
- **Xiph.Org RNNoise 0.2** (BSD-3-Clause) — instant-init fallback during background model warmup.
- **usbip-win2** (GPL-2.0, Vadym Hrynchyshyn) — WHQL-signed Virtual USB Host Controller driver powering isolated virtual outputs and microphones.

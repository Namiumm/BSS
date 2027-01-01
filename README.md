<img src="assets/app_icon.png" width="64" height="64" alt="Bettter Sound System — GIGA-BLOOD">

# Bettter Sound System (BSS) — GIGA-BLOOD Mainline (v3.5)

A lightweight, ultra-low-latency, native Windows audio channel mixer, virtual audio router, and studio DSP rack inspired by the matrix workflow of Elgato Wave Link — powered by **GIGA-BLOOD**, written in zero-GC [Blood](https://github.com/anomalyco/blood) `v0.0.28` (native AVX2/FMA Audio Engine & Pro Studio DSP Core + ultralight System Tray Daemon + Direct3D 12/DirectWrite GPU UI).

- **100% Blood Build & Test Suite (ZERO C++ / CMake / Rust required to build or test!)** — 50 Pure-Blood unit & regression tests (`blood test`), including full Pro Studio DSP, SPSC RingBuffer, Anti-Static ASRC, Spectral Voice Denoiser, Polyphonic Soundboard, full `MixerGraph`, and compiler-enforced `@budget(max_heap_allocs: 0)` proofs!
- **Ultralight Blood Tray Presence** — embedded dripping-blood PE icon (zero disk I/O), automatic `TaskbarCreated` Explorer-restart recovery, live tooltip (`GIGA-BLOOD v3.5 · 2.0 ms · Mic LIVE/MUTED`), instant focus-or-launch UI click, and quick Mute/Stop-Sounds/Reload/Exit menu in a **~7.5 MB RAM / 0.0% idle CPU** daemon!
- **2.00 ms engine quantum (`96 frames @ 48 kHz`, −80% vs 10 ms)** · **`0 XRuns`** under 100% 8-core CPU saturation
- **15.1 µs binary soundboard IPC · 32.9 µs binary fader IPC · `1.18 µs` GPU VU quad patch**
- **100% drop-in compatible** with existing `%APPDATA%\BettterSoundSystem\config.json`, `\\.\pipe\GigaAudioIPC_v1`, `usbip-win2` virtual USB mics/channels, and **GigaDeck** Stream Deck Plus.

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
| Background Daemon & Tray Footprint | `~120 MB` monolithic | **`~7.5 MB` RAM · `0.0%` idle CPU** | **−94% RAM** |
| Build & Test Dependencies | Visual Studio + CMake + Rust | **Blood `v0.0.28` + LLVM/Clang ONLY** | **1 toolchain** |

## Architecture

- **`GigaBlood/` (Mainline — 100% Blood `v0.0.28`):**
  - `pkg/core`: Complete pure-Blood real-time audio engine & mastering DSP stack — 32-wide AVX2/FMA stereo mixing, metering & C1 Padé soft-clipping, lock-free SPSC `StereoRingBuffer` + `AtomicSpscCursor`, zero-copy 4-point cubic Hermite ASRC (with Issue #3 zero-crossing anti-static continuity), 64-bit 8-band Parametric EQ (with 24 dB/oct HPF24 & surgical Notch), Pro Broadcast Compressor (SC HPF, RMS+Peak, soft knee, 2 ms lookahead, auto-makeup), Pro Relative-Sibilance Split-Band De-Esser, 1.5 ms Lookahead Clipguard Limiter (`<2%` THD, 0 flat-tops), 64-band 1024-pt FFT Live RTA, Pure-Blood Adaptive Spectral Voice Denoiser (clean speech unity + `>18 dB` broadband hiss suppression + Mono-Smart 1-sided XLR L/R preservation), Polyphonic `SoundboardEngine` + pure-Blood RIFF/WAV decoder, and full `MixerGraph` — all verified `@budget(max_heap_allocs: 0)` with **36 Pure-Blood engine & DSP tests**!
  - `apps/giga` (`Giga.exe`): Headless `HIGH_PRIORITY_CLASS` background audio daemon with **ultralight Blood System Tray presence** (embedded PE icon, `TaskbarCreated` auto-recovery, live mic/latency tooltip, focus-or-launch UI), Global Hotkeys, Smart Switch failover, debounced 400 ms config flush, concurrent Named Pipe IPC with direct in-pipe binary fast-paths, and full CLI (`status`, `devices`, `sessions`, `channels`, `mixes`, `mute`, `vol`, `sound`, `reload`, `stop`, `ui`, `bench`).
  - `apps/gigaui` (`GigaUI.exe`): Native Direct3D 12 + DirectWrite GPU desktop mixer with direct GPU `LiveBox` VU patching, zero-redraw adaptive polling, Soundboard Studio + Pop-Out Adjustments window, Audio Flow graph, and FX Rack.
  - `pkg/model`, `pkg/bridge`: PascalCase `config.json` model & sanitizer, and lean zero-dependency C11 Win32 tray/IPC/OS bridge compiled natively by `blood build`.
- **`BssAudioEngine/` & `BssDeepFilter/` (Optional Native Windows Driver / Neural Plugin Modules):**
  - Preserved in-tree for optional `-BuildNativeDrivers` builds (`usbip-win2` virtual USB driver host, VST3 hosting, and DeepFilterNet 3 DLL).
- **`BssRust/` (Legacy Reference):**
  - Preserved in-tree for reference or optional builds via `.\build.ps1 -BuildLegacyRust`.

## Building from Source

Requires Windows 10/11 x64 and [Blood](https://github.com/anomalyco/blood) (`v0.0.28+`) + LLVM/Clang — **no CMake, Visual Studio C++, or Rust required!**

```powershell
# Type-check, lint, run all 50 Pure-Blood Engine/DSP/UI tests, and build Release LTO binaries
.\build.ps1 -Configuration Release -RunTests

# Run ultralight Blood tray daemon + GPU UI
.\GigaBlood\dist\Giga.exe --minimized
.\GigaBlood\dist\GigaUI.exe
```

To package the standalone `.msi` installer (requires [WiX Toolset v5](https://wixtoolset.org/)):

```powershell
.\installer\build_msi.ps1
```

# GIGA-BLOOD v3.5 — Native Blood (`v0.0.28`) Mainline for Bettter Sound System

Ultra-optimized, zero-GC **Blood** implementation of **Giga / Bettter Sound System** (`giga_core` + `Giga.exe` daemon/CLI + `GigaUI.exe` Direct3D 12 / DirectWrite GPU mixer) with 100% drop-in compatibility for `%APPDATA%\BettterSoundSystem\config.json`, `BssAudioEngine.dll`, `\\.\pipe\GigaAudioIPC_v1`, and **GigaDeck** Stream Deck Plus.

## Workspace Layout

| Package | Path | Purpose |
|---|---|---|
| `giga_core` | `pkg/core/` | Zero-alloc (`@budget(max_heap_allocs: 0)`), trap-free (`@overflow(wrap)`) AVX2/FMA DSP kernels: 32-wide branchless fused Mix+Meter+Clip, zero-copy contiguous-run Hermite ASRC, register-resident lookahead Biquad EQ (`f32x2` / `f64x2`), PCM16↔F32 |
| `giga_model` | `pkg/model/` | PascalCase `@derive(std.Json)` `MixerConfig` schema (default `48 kHz / 96 frames = 2.0 ms`), sanitizer, defaults, Smart Switch failover resolver, global hotkey registry, modern + legacy `GigaDeck` IPC wire types |
| `giga_bridge` | `pkg/bridge/` | Zero-dependency C11 Win32 bridge (`native/giga_win.c`) + typed Blood `extern service NativeWin` wrapper (`BssAudioEngine.dll` loader, concurrent multi-client Named Pipe IPC with direct in-pipe binary control fast-paths, zero-re-encode JSON & binary snapshot builders, System Tray, Win32 hotkeys, RAM trimmer) |
| `giga` | `apps/giga/` | `Giga.exe` event-driven `HIGH_PRIORITY_CLASS` audio daemon (`WaitForMultipleObjects` instant IPC wakeup, debounced 400 ms config flush, `~7 MB` RAM, `0.0%` idle CPU) + ANSI CLI (`status`, `devices`, `sessions`, `channels`, `mixes`, `mute`, `vol`, `sound`, `reload`, `stop`, `ui`, `bench`) |
| `gigaui` | `apps/gigaui/` | `GigaUI.exe` native Direct3D 12 + DirectWrite GPU mixer (`pkg/ui` + `pkg/ui/app`) with direct GPU `View.live_box` / `FrameBuffers` VU patching (`1.18 µs`, 0 rebuilds), adaptive zero-redraw event loop, binary 1-byte meter polls (`'B'`/`'S'`), and stack-encoded binary control opcodes (`'V'`/`'C'`/`'M'`/`'O'`/`'T'`/`'X'`/`'A'`) |

## Verified Performance (AVX2/FMA + LTO Full, 8-Core 100% CPU Stress Tested)

| Metric | Legacy Baseline | GIGA-BLOOD v3.5 | Improvement |
|---|---|---|---|
| Engine Mix Block Quantum (`48 kHz`) | `10.00 ms` (`480 fr`) | **`2.00 ms`** (`96 fr`) | **−80.0%** |
| Control-to-Output Reaction (IPC + Quantum + Smoother + Wake) | `23.30 ms` | **`4.56 ms`** | **−80.4%** |
| Wired Output Pipeline (`IAudioClient3` WaveRT / USB DAC) | `34.00 ms` | **`6.50 ms`** | **−80.9%** |
| Virtual USB Mic Output (Discord / OBS Feed) | `42.00 ms` | **`10.00 ms` avg** | **−76.2%** |
| Gain / Mute / Route Smoother (95% Step Settle) | `7.80 ms` | **`2.48 ms`** | **−68.2%** |
| Binary Soundboard IPC (`'A'` / `'T'` / `'X'`) | `~450 µs` JSON | **`15.1 µs` med** (`24.6 µs` p95) | **−96.6%** |
| Binary Fader IPC (`'V'`) under 100% 8-Core CPU Burn | `~450 µs` JSON | **`32.9 µs` med** (`56.3 µs` p95) | **−92.7%** |
| GPU VU Meter Frame Patch (`LiveBox`) | `288 µs` rebuild | **`1.18 µs`** (`0` allocs) | **−99.6%** |
| Daemon Footprint & Stress Stability (15 s 100% All-Core) | `~120 MB` RAM | **`7.1 MB` RAM · `0.0%` idle · `0 XRuns`** | **−94% RAM · 0 glitches** |

## Build & Verify

```powershell
$env:BLOOD_CPU = "x86-64-v3" # or "native" for local CPU tuning
blood check --all-errors
blood lint
blood test
blood build apps/giga --release --opt 3 --lto full -o dist\Giga.exe
blood build apps/gigaui --release --opt 3 --lto full -o dist\GigaUI.exe
.\embed-icon.ps1 -ExePath "$PWD\dist\Giga.exe" -IcoPath "$PWD\assets\giga.ico"
.\embed-icon.ps1 -ExePath "$PWD\dist\GigaUI.exe" -IcoPath "$PWD\assets\giga.ico"
blood-scanner scan .
```

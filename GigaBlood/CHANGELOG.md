# Changelog

## 3.5.0

- **80% Lower Audio Output Latency & Responsiveness:**
  - Lowered engine block quantum from `480` frames (`10.0 ms`) to `96` frames (`2.00 ms` @ 48 kHz) with block-rate-normalized meter ballistics, FX tail timers, and sub-15 µs hybrid waitable-timer + `_mm_pause()` active pacing (`0.0%` idle CPU).
  - Upgraded WASAPI render and capture streams to `IAudioClient3` + `AUDCLNT_STREAMOPTIONS_RAW` + `InitializeSharedAudioStream(minPeriod)` with clean fallbacks and an instant `<50 µs` producer `dataEvent_` wakeup.
  - Tightened gain/mute/routing smoother (`kSmoothCoeff = 0.025`, `2.48 ms` to 95% settle), Virtual USB Mic output target (`32 ms` → `~8 ms` avg), and Virtual USB Channel Sink buffers (`10/12 ms` → `6/8 ms`).
  - Made `AudioEngine::getTelemetry()` 100% lock-free (zero `stateMutex_` contention at 500 Hz block rate).
  - Added stack-encoded binary control IPC frames (`'V'`, `'C'`, `'M'`, `'O'`, `'T'`, `'X'`, `'A'`) with direct in-pipe soundboard execution (`15.1 µs` median) and immediate engine pre-fire for faders/matrix cells (`32.9 µs` median under 100% 8-core CPU burn, `0 XRuns`).
- **Zero-Redraw GPU Mixer UI (`GigaUI.exe`):**
  - Direct GPU `View.live_box` + `FrameBuffers` VU patching (`1.18 µs` per tick, zero layout rebuilds), adaptive idle sleep (`50 ms` active → `250 ms` silent → `500 ms` Settings → `1500 ms` minimized), and 1-byte binary meter/status polling (`'B'` / `'S'`).
  - Multi-resolution (`16px`–`256px`) dripping-blood Gigachad PE icon embedded into `Giga.exe` and `GigaUI.exe`, system tray, window icons (`WM_SETICON`), and crimson window edge accent.
- **AVX2/FMA Zero-Alloc Blood DSP (`giga_core`):**
  - Single-pass 32-wide branchless Mix+Meter+Clip (`139.3 ns`), register-resident lookahead Biquad EQ (`605.7 ns`), and zero-copy contiguous-run Hermite ASRC (`524.8 ns`), verified `@budget(max_heap_allocs: 0)`.
- **Security & Portability:**
  - `blood-scanner` 100/100 score, `0` lint findings, portable DLL/icon path resolution with zero machine-specific paths.

## 3.0.0

- Initial native Blood `v0.0.28` rewrite of Giga (`giga_core`, `giga_model`, `giga_bridge`, `giga`, `gigaui`) with 100% drop-in compatibility for `config.json`, `BssAudioEngine.dll`, `\\.\pipe\GigaAudioIPC_v1`, and GigaDeck.

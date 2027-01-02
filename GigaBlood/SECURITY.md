# Security Policy

## Supported Versions

| Version | Supported |
| --- | --- |
| 3.5.x | Yes |

## Native FFI Boundary

GIGA-BLOOD is a local Windows audio mixer and GPU desktop client. Pure DSP and configuration packages (`giga_core`, `giga_model`) contain zero native code and zero heap allocations on audio paths.

Native FFI is isolated strictly to:
- `pkg/bridge/native/giga_win.c` (explicitly allowlisted in `pkg/bridge/package.blood`): dynamic loading of `BssAudioEngine.dll`, local Named Pipe IPC (`\\.\pipe\GigaAudioIPC_v1`), Win32 system tray, global hotkeys, and DWM window theming.
- Official Blood `ui` / `ui.app` packages for Direct3D 12 / DirectWrite rendering in `GigaUI.exe`.

No network listeners are opened and no telemetry leaves the local machine.

## Reporting a Vulnerability

If you discover a security issue, please report it privately to the project maintainer rather than opening a public issue. Include steps to reproduce and affected files; valid reports will be patched and noted in `CHANGELOG.md`.

# `pipa-audio-sync` — Windows Core Audio -> `pipaamp.sys` Volume & Mute Bridge

Zero-dependency Windows 11 ARM64 (and x64) user-mode bridge for Xiaomi Pad 6 (`pipa`) quad AW88261 smart speaker amplifiers (`\\.\PipaAmp0..3`).

## What It Does
- Monitors the Windows default render audio endpoint (`eRender` / `eConsole`) via Win32 Core Audio (`IAudioEndpointVolumeCallback` + `IMMNotificationClient`).
- Automatically re-binds if the Windows default playback device changes.
- Maps Windows master volume scalar (`0..100%`) using a logarithmic curve (`-20 * log10(scalar)`, default `48 dB` range) into AW88261 `0.125 dB` attenuation steps (`SYSCTRL2[9:0]`).
- **Always respects hardware safety limits**:
  - Queries each amplifier's kernel-enforced `MinVolAtten` floor (`IOCTL_PIPAAMP_GET_VOLUME`, default `0x0060` = `-12.0 dB`).
  - Never unmutes an amplifier where `EnableSpeakerAmp = 0` in the registry.
  - Applies safe attenuation *before* unmuting, and mutes *before* parking attenuation at max (`0x03FF`).

## Building (Windows / MSVC)

```powershell
msbuild tools\pipa-audio-sync\pipa_audio_sync.vcxproj /p:Configuration=Release /p:Platform=ARM64
```

Output: `tools\pipa-audio-sync\ARM64\Release\pipa-audio-sync.exe` (statically linked `/MT`, no VC++ redistributable needed).

## CLI Usage

```powershell
# Inspect Windows default audio endpoint and all 4 AW88261 amps (works read-only)
pipa-audio-sync.exe --status

# Sync current Windows master volume/mute once (requires Administrator / SYSTEM)
pipa-audio-sync.exe --once

# Run live foreground monitor (Ctrl+C to stop)
pipa-audio-sync.exe --watch --verbose

# Optional: only sync when default endpoint name contains "Qualcomm" and mute speakers otherwise
pipa-audio-sync.exe --watch --endpoint-filter Qualcomm --mute-on-mismatch

# Manual controls
pipa-audio-sync.exe --set-volume 70
pipa-audio-sync.exe --set-mute 1
pipa-audio-sync.exe --reinit
```

## Installing as a Windows Service or Logon Task

Run in an **Administrator** PowerShell prompt:

```powershell
# Install as an auto-start Windows Service (depends on Audiosrv)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools\pipa-audio-sync\install_pipa_audio_sync.ps1 -Mode Service

# Or install as an elevated interactive Logon Scheduled Task
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools\pipa-audio-sync\install_pipa_audio_sync.ps1 -Mode Task

# Check status / uninstall
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools\pipa-audio-sync\install_pipa_audio_sync.ps1 -Mode Status
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools\pipa-audio-sync\install_pipa_audio_sync.ps1 -Mode Uninstall
```

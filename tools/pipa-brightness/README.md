# `pipa-brightness` — Xiaomi Pad 6 (`pipa`) Backlight Tray & CLI Utility

Zero-dependency Windows 11 ARM64 user-mode brightness utility for [`drivers/ktz8866/`](../../drivers/ktz8866/) (`\\.\PipaBacklight`).

## Features
- **Smooth 0–100% slider & presets**: left-click the system tray icon to open a touch-friendly popup slider (`1..100%`) with quick presets (`10%`, `25%`, `50%`, `75%`, `100%`) and a live **Perceptual Gamma Curve** toggle.
- **KTZ8866 gamma curve & hardware dimming ramp**: controls `ktz8866.sys` via buffered IOCTLs (`IOCTL_KTZ8866_GET_BRIGHTNESS` `0x800`, `SET_BRIGHTNESS` `0x801`, `RELOAD_REGISTRY` `0x802`, `GET_CONFIG` `0x803`, `SET_CONFIG` `0x804`).
- **Global hotkeys** (native C app):
  - `Win + Alt + Up`: increase brightness by `5%`
  - `Win + Alt + Down`: decrease brightness by `5%`
  - `Win + Alt + 0`: toggle panel blank (`0%`) / restore active brightness
  - Automatically falls back to `Ctrl + Alt + Up/Down` if `Win + Alt` is already registered.
- **Reboot persistence**:
  - `ktz8866.sys` persists `Brightness`, `GammaCurve`, and `RampStepMs` in its PnP device hardware registry key (preserved across driver updates via `FLG_ADDREG_NOCLOBBER` `0x00010003` in `ktz8866.inx`).
  - `pipa-brightness` also mirrors preferences to `HKCU\Software\woa-pipa\PipaBrightness` for `--restore` and supports **Start with Windows** (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run\PipaBrightness`).
- **No Administrator elevation required**: `ktz8866.inx` grants Authenticated Users (`AU`) read/write access on `\\.\PipaBacklight`.

## Usage

### Native Win32 ARM64 App (`pipa-brightness.exe`)
```bat
pipa-brightness.exe                  & :: Launch system tray slider + hotkeys
pipa-brightness.exe --get            & :: Query brightness, display state, gamma, ramp, DAC
pipa-brightness.exe --set 65         & :: Set brightness to 65% (0 blanks panel)
pipa-brightness.exe --raw 1009       & :: Set raw 11-bit logical brightness (0..2047)
pipa-brightness.exe --step +10       & :: Step brightness up/down by N%
pipa-brightness.exe --gamma 1        & :: Enable (1) or disable (0) quadratic gamma curve
pipa-brightness.exe --ramp 512       & :: Set KTZ8866 hardware ramp duration (0..32768 ms)
pipa-brightness.exe --reload         & :: Reload Brightness/Gamma/Ramp from device key
pipa-brightness.exe --restore        & :: Restore saved HKCU preferences
```

### Zero-Build PowerShell Fallback (`pipa-brightness.ps1`)
Works immediately on Windows 11 ARM64 without compiling:
```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\pipa-brightness.ps1 -Tray
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\pipa-brightness.ps1 -Get
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\pipa-brightness.ps1 -Set 60
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\pipa-brightness.ps1 -Gamma 1 -RampMs 512
```

## Building `pipa-brightness.exe` (ARM64)
```bat
msbuild tools\pipa-brightness\pipa-brightness.vcxproj /p:Configuration=Release /p:Platform=ARM64
```
Output: `tools\pipa-brightness\ARM64\Release\pipa-brightness.exe` (statically linked CRT, zero external DLL dependencies).

# `pipa-control` — Unified Xiaomi Pad 6 (`pipa`) Windows 11 ARM64 Control Center

Lightweight, zero-dependency Win32 ARM64 system tray and CLI utility unifying all core `woa-pipa` hardware controls in one place.

## Features
1. **Backlight & Native Windows Brightness Sync (`\\.\PipaBacklight`)**:
   - Touch-friendly `1–100%` slider with 25 ms rate-limited I2C updates, `KTZ8866` perceptual gamma toggle, and `Win+Alt+Up/Down/0` hotkeys.
   - Subscribes to `GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS` (`RegisterPowerSettingNotification`) so the built-in Windows Quick Settings brightness slider and keyboard brightness keys drive `ktz8866.sys` natively.
2. **Auto-Brightness (ALS -> `ktz8866`)**:
   - Toggleable **Auto-Brightness (ALS)** mode polling the Windows Ambient Light Sensor (`ISensorManager` / `SENSOR_TYPE_AMBIENT_LIGHT`) every 1.5 s with 6% hysteresis deadband and smooth `<= 4%` steps. Gracefully no-ops when SLPI sensors are not installed and never wakes a blanked/off display.
3. **Display Refresh Rate Switcher (`60 / 120 / 144 Hz`) & AC/Battery Auto-Switching**:
   - Uses `EnumDisplaySettingsW` + `ChangeDisplaySettingsExW` (`CDS_TEST` validated before applying with `CDS_UPDATEREGISTRY`).
   - Toggleable **Auto AC/Battery Profile** (`PBT_APMPOWERSTATUSCHANGE`): automatically switches to `144 Hz` (fallback `120 Hz`) + `Balanced` on AC and `60 Hz` + `Eco` on battery (customizable via `HKCU\Software\woa-pipa\PipaControl`: `AcRefreshHz`, `BatRefreshHz`, `AcCpuProfile`, `BatCpuProfile`).
4. **Quad AW88261 Smart Speaker Mute & Speaker EQ Profile Switching (`\\.\PipaAmp0..3`)**:
   - Displays online speaker count and attenuation (dB) via `IOCTL_PIPAAMP_GET_VOLUME`, provides one-click Mute/Unmute (`IOCTL_PIPAAMP_SET_MUTE`), and dynamically populates the **Speaker EQ Profile** submenu from `aw882xx_acf.bin` via `IOCTL_PIPAAMP_GET_PROFILE` / `SET_PROFILE` (`0x806` / `0x807`).
5. **Battery Status & 80% Charge Limit (`\\.\PipaBatt`)**:
   - Reads live battery SoC, AC status, and active charge-limit policy via `IOCTL_PIPABATT_GET_STATUS` (`0x805`) with `GetSystemPowerStatus` + registry fallback.
   - One-click **80% Battery Charge Limit** toggle via `IOCTL_PIPABATT_SET_CHARGE_LIMIT` (`0x804`: `LimitPct=80, BypassMode=1` / `0=off`), persisting to `Services\pipabatt\Parameters`.
6. **CPU EPSS Power Profile Switcher (`Eco / Balanced / Turbo`)**:
   - Reads/writes `HKLM\SYSTEM\CurrentControlSet\Services\qcpep8250\Parameters\CpuPerfProfile` (`0=Eco`, `1=Balanced`, `2=Turbo`), requesting one-shot UAC elevation only when changing HKLM from a non-elevated tray session.
7. **Live Hardware Telemetry Window (`Hardware Telemetry...`)**:
   - Modeless Win32 status dialog auto-refreshing every 2 s while open, displaying SoC TSENS temperatures & EPSS profile, live battery SoC/voltage/current/wattage & fast-charge policy, backlight/ALS state, and SCM service health for `pipagpu`, `pipaamp`, `pipapwr`, `nt36532spi`, `pipahall`, and `pipausbc`.

## CLI Usage
```bat
pipa-control.exe                             & :: Launch unified system tray panel
pipa-control.exe --status                    & :: Print live hardware telemetry summary
pipa-control.exe --brightness 65             & :: Set KTZ8866 brightness (0..100%)
pipa-control.exe --hz 120                    & :: Switch display refresh rate (60|120|144)
pipa-control.exe --mute 1                    & :: Mute (1) or unmute (0) quad speakers
pipa-control.exe --eq 0                      & :: Select AW88261 speaker EQ profile (0..N-1)
pipa-control.exe --charge-limit 80           & :: Set 80% charge limit (0 to disable)
pipa-control.exe --profile balanced          & :: Set CPU EPSS profile (eco|balanced|turbo)
```

## Build & Install
```bat
msbuild tools\pipa-control\pipa-control.vcxproj /p:Configuration=Release /p:Platform=ARM64
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools\pipa-control\install_pipa_control.ps1 -Action Install
```
Use `-Mode Task` (as Administrator) to install as an elevated logon task so CPU profile, AC/Battery auto-switching, and charge-limit registry writes work without UAC prompts.

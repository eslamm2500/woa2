# USB Type-C, Fast Charging & Battery Bring-up Guide on Xiaomi Pad 6 (`pipa`) — Phase 12

This guide explains how to deploy, configure, and test the **battery subsystem (`PM8150B`)**, **2:1 fast-charge pump (`bq2597x` / `sc8551`)**, and **USB Type-C port (OTG / USB 3.0 / PD / DisplayPort Alt-Mode)** on **Xiaomi Pad 6 (`pipa` — SM8250-AC)** using Qualcomm Kona BSP drivers and custom drivers (`qcpep8250`, `pipausbc`, `pipabatt`).

---

## 0. Hardware Map & Driver Architecture on `pipa`

| Component | Bus / Physical Base | ACPI `_HID` | Driver | Role |
|---|---|---|---|---|
| **Native PM8150B Fuel Gauge (Default)** | SPMI Arbiter v5 EE0 (`0x0C440000` / `0x0E600000`, SID 2 `@0x4000`/`@0x1000`) | `PIPA\PM8150B_BATT` (child PDO of `pipapwr`) | `pipafg.sys` (`drivers/pipafg/`) | Standalone `battc.sys` miniclass (`WDFWAITLOCK` + `BattSampleWork` `PASSIVE_LEVEL` SPMI polling with per-register contention retry & glitch-preserving cache, cached SID 2 APIDs, temperature sanity clamping, thresholded `BatteryClassStatusNotify`, and post-sleep `BattD0Exit`/`BattD0Entry` refresh); **selected by default (`-BatteryDriver pipafg` / `--battery-driver pipafg`)** while Kona `qcbattmngr8250`/`qcbattminiclass8250` are automatically skipped to prevent duplicate battery devices |
| **PMIC Battery & Fuel Gauge (Kona BSP Alternative)** | SPMI / PM8150B | `ACPI\QCOM2531` (`PMBT`), `ACPI\QCOM252D` (`PMBM`), `ACPI\QCOM257F` (`BCL1`), `ACPI\QCOM2512` (`ADC1..3`) | `qcbattmngr8250`, `qcbattminiclass8250`, `qcfgbcl8250` + `qcfgbclext8250`, `qcadc8250` | Legacy Kona battery stack; `qcbattmngr8250`/`qcbattminiclass8250` are skipped by default (`pipafg` mode) and enabled only via `--battery-driver kona` / `-BatteryDriver kona` (which sets `pipapwr\DisableBatteryChild=1`), while `qcfgbcl8250` and `qcadc8250` remain active in all modes |
| **2:1 Fast-Charge Pump** | `i2c16` (`QUP2 SE2 @ 0x00888000`) addr `0x66`, IRQ `GPIO 68` | `ACPI\PIPA2597` (`TI BQ25970` / `Southchip SC8551`) | `pipabatt.sys` (`drivers/pipabatt/`) | Telemetry monitor (`VBUS/IBUS/VBAT/IBAT/VOUT/TDIE`), OVP/OCP protection (alarm <= fault clamping), **30 s hardware watchdog** (`BQ_CTL_WATCHDOG_30S`, immediate timer re-arm `<= 10 s`) + pre-enable & runtime **thermal/voltage/fault safety cutback** (`>= 85.0 C`, `>= 4.45 V`, or active `FLT_STAT`/`AC_OVP_STAT`) + S0ix ADC power-down & lazy resume retry; **charge pump disabled by default (`EnableFastChargePump=0`)** |
| **PMIC Type-C Controller** | SPMI / PM8150B (`LDO2_A 3.1V`) | `ACPI\QCOM2582` (`PTCC`) | `qcpmictcc8250` | Detects USB-C attach/detach, CC1/CC2 orientation, and initial role swap |
| **USB Type-C Port Manager (UCM-TCPM)** | Bound to `PTCC` & `CFSA` | `ACPI\QCOM257D` (`UCP0`, `_CID QCOMFFE4`) | `qcusbctcpm8250` | Negotiates USB PD (`Sink 5V/3A, 5-9V/5A`, `Source 5V/3A`) and DisplayPort Alt-Mode (`SVID 0xFF01`, `VDO 0x1C46`) |
| **SBU / Analog Audio Switch** | `i2c15` (`QUP2 SE1 @ 0x00884000`) addr `0x42` | `ACPI\FSA04480` (`CFSA`) | `pipausbc.sys` (`drivers/pipausbc/`) | Routes SBU lines (`AUX`/`HPD`/Audio), preserves mode across `D0Exit`/`D0Entry`, and auto-syncs `PIPAUSBC_MODE` to peer `PS5169` via `modeSyncWorkItem` when `EnableAutoMode=1` |
| **USB3 / DP-Alt Redriver** | `i2c17` (`QUP2 SE3 @ 0x0088C000`) addr `0x28` | `ACPI\PIPA5169` (`Parade PS5169`) | `pipausbc.sys` (`drivers/pipausbc/`) | Break-before-make SuperSpeed USB3 & DisplayPort Alt-Mode (2-lane / 4-lane) lane switching with synchronized DP AUX (`0xA0`) & HPD (`0xA1`, plus `IOCTL_PIPAUSBC_SET_HPD` for low/high/IRQ_HPD pulse), preserving `savedMode` + customized EQ regs (`0x50..0x5E`) across `PipaUsbcD0Exit` (`PS5169_MODE_SAFE`) / `D0Entry` resume |
| **Dual-Role USB 3.0 Controller** | `0x0A600000` (DWC3) | `ACPI\QCOM2597` / `QCOM2598` (`URS0`, `_CID QCOMFFE1`) | `urssynopsys.inf` + `qcursext.inf` + `QcXhciFilter8250` + `qcusbfn8250` + `QcUsbFnSsFilter8250` | Switches USB Host (OTG) and USB Device (MTP/ADB/Serial) roles |
| **Clocks & Power Rails** | `PEP0` | `ACPI\QCOM2519` | `qcpep8250` (`qcpep.sys`) | Keeps `QUP2 SE1..3` & `usb30_prim_gdsc` alive and actively votes `PPP_RESOURCE_ID_LDO2_A` (`3.1 V`) when `UsbTypecKeepOn=1` |

---

## 1. Mandatory Safety Rules Before Starting

1. **Always test UEFI images via `fastboot boot` first** (do not `fastboot flash` before full validation):
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
   Ensure the UEFI image includes:
   `--pipa-qup --pipa-i2c15 --pipa-battery --pipa-typec` (all enabled in `.github/workflows/build-uefi.yml`).
   > **Important:** `Drivers\SOC\I2C\qci2c8250.inf` requires those DSDT patches so it does not probe unused MTP buses and cause an SError/CPU hang (`0x101`).
2. **Charge Pump Safety, Watchdog & Thermal Cutback (`bq2597x` / `sc8551`)**:
   - `pipabatt.sys` starts **by default in read/monitor-only mode (`EnableFastChargePump = 0`)** with the hardware watchdog disabled.
   - Hardware protection thresholds remain locked to `sm8250-xiaomi-pipa-pipamainline.dts`:
     * `BAT OVP = 4550 mV` (`Alarm = 4525 mV`)
     * `BUS OVP = 12000 mV` (`Alarm = 11000 mV`)
     * `BUS OCP = 3800 mA` (`Alarm = 3500 mA`)
     * `Die Thermal = 145 C`, `AC OVP = 14 V`
   - When the pump is enabled (`EnableFastChargePump = 1` or `IOCTL_PIPABATT_SET_PUMP(1)`), `pipabatt.sys` first samples settled ADC telemetry and verifies safety gates (`DieTempCx10 < 850`, `VbatMv < 4450`, and no active `FLT_STAT` / `AC_OVP_STAT` fault) before setting `CHG_EN`, activates the **30 s hardware watchdog** (`BQ_CTL_WATCHDOG_30S` in `BQ_REG_CONTROL` `0x0B`, immediately re-arming the poll timer to `100..10000` ms) and pets it each poll so a system hang drops the pump cleanly within 30 s, and automatically executes a **safety cutback** (`PipaBattSetPumpLocked(FALSE)`) if `DieTempCx10 >= 850` (`85.0 C`), `VbatMv >= 4450` (`4.45 V`), or any hardware fault asserts. On `D0Exit`, the pump and continuous ADC are disabled for S0ix power savings; on `D0Entry`, any transient I2C wake error is automatically retried on the next poll/IOCTL.
   - **Smart Fast-Charging Curve & 80% Charge Limit (`pipabatt` + `pipafg`)**:
     * `pipafg.sys` publishes live `FgSocPct`, `FgTempCx10`, and `FgOnline` to `Services\pipafg\Parameters`; `pipabatt.sys` automatically tapers `BUS_OCP` to `2500 mA` above `80%` SoC (`PIPABATT_POLICY_TAPER_SOC`) and to `2000 mA` at `>= 42.0 C` battery / `>= 65.0 C` die (`PIPABATT_POLICY_TAPER_TEMP`), cutting back the pump at `>= 45.0 C` battery or `>= 85.0 C` die.
     * **80% Charge Limit / Bypass Mode**: Configure `ChargeLimitPct` (`0` = disabled, `50..100`, e.g., `80`) and `ChargeLimitBypass` (`1` = pause pump at limit with `3%` hysteresis) via `Services\pipabatt\Parameters` or `IOCTL_PIPABATT_SET_CHARGE_LIMIT` (`0x804`) / `IOCTL_PIPABATT_GET_STATUS` (`0x805`) (used by `pipa-control.exe`). Optional `SecondaryPumpMask` telemetry tracks `smb1390@10/@18` and `hl6111r@25` on `i2c15`.
   - **USB-C Analog Audio Accessory Switching (`pipausbc`)**:
     * `IOCTL_PIPAUSBC_SET_AUDIO_MODE` (`0x805`) switches `FSA4480` between `OFF` (`0`), `CTIA` (`1`), `OMTP` (`2`), and `HEADPHONES_ONLY` (`3`) for passive USB-C -> 3.5 mm adapters while automatically isolating peer `PS5169` into `PS5169_MODE_SAFE` (`0x80`).
   - **Do not enable `EnableFastChargePump = 1`** until normal `PM8150B` (`Win32_Battery`) charging and `pipabatt` telemetry (`BattVbusMv`, `BattVbatMv`, `BattDieTempCx10`, `ChgFaultFlags = 0`) are verified stable.
3. **Warning regarding `qcusbcucsi8250.inf` (`UCSI`)**:
   - **Never install** `Drivers\USB\UCSI\qcusbcucsi8250.inf`! It binds to `ACPI\QCOM25A9` (`HID_UCS0`), which is disabled on `pipa`. Instead, `pipa` uses `PTCC` (`QCOM2582`) + `qcusbctcpm8250.inf` (`QCOM257D`).
4. **Snapshot & Rollback**:
   - `phase12_typec_battery.ps1` (unless `-SkipSnapshot` is passed) backs up the entire `Windows\System32\config` hive directory and writes its path to `LAST_CONFIG_SNAPSHOT.txt`. To restore: `scripts\windows\RUN_PHASE5_UNDO2.bat`.

---

## 2. Required Packages from CI & Kona BSP

1. Download the latest `pipa-drivers-arm64` artifact from `.github/workflows/qcpep8250-arm64.yml` (contains all 9 test-signed ARM64 drivers including `qcpep8250/`, `pipapwr/`, `pipausbc/`, `pipabatt/`, `pipafg/`, `pipagpu/`, and `pipa_test_cert.cer`).
2. Download the latest `pipa-uefi-images` artifact from `.github/workflows/build-uefi.yml` (built with `--pipa-battery --pipa-typec`).
3. Ensure `kona_bsp\` is located next to `woa-pipa\` (or pass its path via `-KonaBspDir` / `--kona-drivers`).

---

## 3. Deployment from Windows (`phase12_typec_battery.ps1`)

Boot the tablet into **UEFI Mass Storage** mode (hold **Vol Down** at the Silicium screen or boot `Mu-pipa-automsc.img`, and cancel any Windows format/initialize prompt).

### 3.1 Recommended Full Staging (`StageAll`)
Run as Administrator from `scripts\windows\`:
```bat
RUN_PHASE12_TYPEC_BATTERY.bat
```
Or invoke explicitly with paths:
```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts\windows\phase12_typec_battery.ps1 `
  -Mode StageAll `
  -BatteryDriver pipafg `
  -UsbTypecKeepOn 1 `
  -EnableFastChargePump 0 `
  -KonaBspDir C:\woa\kona_bsp `
  -DriverDir C:\woa\artifacts\pipa-drivers-arm64
```
What `-Mode StageAll` performs:
1. Dynamically locates the tablet 4K-sector UFS disk via `pipa_disk_lib.ps1` (supports **128 / 256 / 512 GB** without hardcoded partition numbers).
2. Takes a full backup of `Windows\System32\config`.
3. Injects the Kona BSP Type-C/ADC/BCL drivers from `scripts\windows\batch_typec_battery.txt` (`qci2c8250`, `qcadc8250`, `qcfgbcl8250`, `qcfgbclext8250`, `qcpmictcc8250`, `qcusbctcpm8250`, `qcursext`, `QcXhciFilter8250`, `qcusbfn8250`, `QcUsbFnSsFilter8250`, `QcUSBAudio8250`) — skipping `qcbattmngr8250.inf` & `qcbattminiclass8250.inf` automatically under the default `-BatteryDriver pipafg` so Windows never shows duplicate battery devices (pass `-BatteryDriver kona` to use Kona `qcbattmngr`/`qcbattminiclass` instead, or `-BatteryDriver both` for A/B debugging).
4. Imports `pipa_test_cert.cer` into offline `ROOT`, `AuthRoot`, and `TrustedPublisher` certificate stores, and injects `qcpep8250.inf`, `pipausbc.inf`, `pipabatt.inf`, plus `pipafg.inf` (when `-BatteryDriver` is `pipafg` or `both`).
5. Configures `UsbTypecKeepOn=1` (under `qcpep` & `qcpep_8480`), `EnableFastChargePump=0` (under `pipabatt` and any enumerated `ACPI\PIPA2597` instance), `DisableBatteryChild` (`0` for `pipafg`/`both`, `1` for `kona` under `pipapwr` and any enumerated `ACPI\PIPA6390` instance), `OsDefaultRoleSwitchMode=1`, and `CrashControl`.
6. **Clears `genpass.inf` / NULL-driver misbinding** on `ACPI\QCOM257D` (`UCP0`) and `ACPI\QCOM250D` (`TLMM`) and sets `ConfigFlags=0x20` so they rebind cleanly to `qcusbctcpm8250.inf` and `qcgpio8250.inf`.
7. Installs `C:\woa_pipa_check\dump_typec_battery.cmd` and registers it in `Run`.

### 3.2 Other `-Mode` Options
- **`DepsOnly`**: Injects only `batch_typec_battery.txt` Kona drivers + `genpass` cleanup.
- **`CustomOnly`**: Imports cert and injects only `qcpep8250` + `pipausbc` + `pipabatt`.
- **`CleanupGenpass`**: Inspects `Enum\ACPI\QCOM257D` and `Enum\ACPI\QCOM250D` without injecting new drivers, removing `genpass.inf` / NULL bindings and setting `ConfigFlags=0x20`.
- **`Dump`**: Updates `C:\woa_pipa_check\dump_typec_battery.cmd`, reads offline `pipausbc` / `pipabatt` telemetry values from the SYSTEM hive, and copies `C:\woa_pipa_check\*` logs back to the PC.

Additional flags: `-SkipSnapshot` skips backing up `System32\config`, `-AutoReboot` sets `CrashControl\AutoReboot=1` (default `0` preserves BSOD info on screen).

---

## 4. Deployment from Linux (`stage_drivers_offline.py --typec-battery`)

When staging onto a mounted Windows partition on Linux (e.g., `/mnt/pipa_win`):

```bash
# Dry-run preview (default)
python3 -B scripts/linux/stage_drivers_offline.py \
  --win-root /mnt/pipa_win \
  --artifacts-dir /path/to/artifacts/pipa-drivers-arm64 \
  --kona-drivers /path/to/kona_bsp/Drivers \
  --typec-battery

# Apply staging + offline registry merge (if hivexregedit is installed)
sudo python3 -B scripts/linux/stage_drivers_offline.py \
  --win-root /mnt/pipa_win \
  --artifacts-dir /path/to/artifacts/pipa-drivers-arm64 \
  --kona-drivers /path/to/kona_bsp/Drivers \
  --typec-battery \
  --battery-driver pipafg \
  --apply-offline-reg \
  --apply
```
> Use `--all` to stage the entire stack (Base + Type-C/Battery + GPU `staged_drivers` when `--staged-dir` is given + Wi-Fi), `--battery-driver {pipafg,kona,both}` (default `pipafg`, which stages `pipafg` and skips duplicate Kona `qcbattmngr8250`/`qcbattminiclass8250`; `kona` omits `pipafg` and sets `pipapwr\DisableBatteryChild=1`), and `--cleanup-genpass` to force merging `pipa_typec_genpass_cleanup.reg` with `hivexregedit`.

---

## 5. Common Troubleshooting (`QCOM257D` Code 10 & `genpass.inf`)

### 5.1 `genpass.inf` Misbinding on `ACPI\QCOM257D` (`UCP0`) and `ACPI\QCOM250D` (`TLMM`)
- **Cause:** On first boot before Qualcomm drivers exist in DriverStore, Windows matches generic compatible ID `_CID = QCOMFFE4` (`UCP0`) or `QCOMFFE3` (`TLMM`) to Microsoft's inbox `genpass.inf` (or attaches a NULL driver with `ConfigFlags=0`). Simply running `DISM /Add-Driver` later leaves those devices stuck until cleared.
- **Fix:** Run cleanup mode:
  ```bat
  scripts\windows\RUN_PHASE12_TYPEC_BATTERY.bat -Mode CleanupGenpass
  ```
  Then verify in `C:\woa_pipa_check\reg_typec_enum.txt` that `Service` is `qcusbctcpm` (for `QCOM257D`) and `qcgpio` (for `QCOM250D`).

### 5.2 `Code 10 / 0xC000009E` on `ACPI\QCOM257D` (`UCP0`)
- **Symptoms:** `qcusbctcpm8250.sys` loads but fails start with `Code 10 (CM_PROB_FAILED_START)` / `0xC000009E` (`STATUS_INSUFFICIENT_RESOURCES`).
- **Checklist:**
  1. Verify `qcpep8250` is running with `UsbTypecKeepOn = 1` (voting `PPP_RESOURCE_ID_LDO2_A = 3.1V` and keeping `usb30_prim_gdsc` + `QUP2` clocks active).
  2. Verify `ACPI\QCOM2582` (`PTCC` / `qcpmictcc8250`) and `ACPI\FSA04480` (`CFSA` at `i2c15:0x42` / `pipausbc`) started cleanly.
  3. Trace with WinDbg using `debug\windbg\pipa_typec_battery_watch.txt`:
     ```text
     $$< C:\path\to\woa-pipa\debug\windbg\pipa_typec_battery_watch.txt
     ```
     and inspect devnode / clock registers:
     ```text
     !devnode 0 1 ACPI\QCOM257D
     !dd [uc] 0x0010F000 L20
     !dd [uc] 0x00152010 L4
     ```
  4. **KDNET-over-USB Note:** When `RUN_PHASE9_KD_ON.bat` is active, `URS0` normally shows `CM_PROB_USED_BY_DEBUGGER` because the kernel debugger owns the USB controller. Disable KDNET via `RUN_PHASE9_KD_OFF.bat` before testing OTG Host / USB Device role switching or DP Alt-Mode monitors.

---

## 6. Post-Boot Verification Checklist (On Tablet)

Run `C:\woa_pipa_check\dump_typec_battery.cmd` as Administrator (or inspect auto-run output):
1. **Battery (`win32_battery.txt` & `pnp_battery.txt`)**:
   - Taskbar battery icon and `Win32_Battery` show a single live battery device with percentage and charge/discharge state.
   - Default `pipafg` mode: `PIPA\PM8150B_BATT` (`pipafg.sys`) reports `Started` with `qcfgbcl` (`QCOM257F`) and `qcADC` (`QCOM2512`), without duplicate `qcbattmngr`/`qcbattminiclass`; polls SPMI at `PASSIVE_LEVEL` (`BattSampleWork`), caches SID 2 APIDs, notifies on `>= 0.5%` SoC or `SetStatusNotify` threshold crossings, and suspends/resumes cleanly (`BattD0Exit`/`BattD0Entry`).
   - Alternative `kona` mode (`-BatteryDriver kona` / `--battery-driver kona`): `QCOM2531` (`qcbattmngr`), `QCOM252D` (`qcbattminiclass`), `QCOM257F` (`qcfgbcl`), and `QCOM2512` (`qcADC`) report `Started`, with `pipapwr\DisableBatteryChild=1`.
2. **Charge Pump Monitor (`reg_pipabatt.txt`)**:
   - `pipabatt` detects `BQ25970` (`0x08`) or `SC8551` (`0x02`/`0x01`) at `i2c16:0x66`, reporting `BattVbusMv`, `BattVbatMv`, `BattDieTempCx10` with `ChgPumpEnabled = 0` and `ChgFaultFlags = 0` (`PollIntervalMs` `100..60000` monitor-only, `100..10000` with 30 s watchdog + `85.0 C` / `4.45 V` cutback when pump active).
3. **Type-C, OTG & DP Alt-Mode (`reg_pipausbc.txt` & `pnp_usbdevice.txt`)**:
   - `pipausbc` detects `FSA04480` (`i2c15:0x42`) and `PIPA5169` (`i2c17:0x28`), auto-syncing `PS5169` lanes on `FSA4480` orientation/mode updates when `EnableAutoMode=1` (`AllowRegWrite=1`), and preserving `PS5169` `savedMode` + customized EQ registers (`0x50, 0x51, 0x52, 0x54, 0x5D, 0x5E`) across D0 exit (`PS5169_MODE_SAFE` `0x80`) and resume.
   - `QCOM2582` (`qcpmictcc`), `QCOM257D` (`qcusbctcpm`), `QCOM2597` (`URS0` + `qcursext`) report `Started`.
   - Functional test: plug in a USB-C flash drive (OTG Host), connect cable to a PC (USB Device), and attach an external USB-C -> HDMI/DP display (DisplayPort Alt-Mode via `PS5169` + `FSA4480` + `UCP0`).

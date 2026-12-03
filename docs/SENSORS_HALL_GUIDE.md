# Touch IRQ, Magnetic Hall Cover (Lid), and SLPI Sensors Bring-up Guide on Xiaomi Pad 6 (`pipa`) — Phase 15

This guide documents the hardware mapping, ACPI contracts, driver architecture, offline staging, and live diagnostics for three input/sensor subsystems on **Xiaomi Pad 6 (`pipa` — SM8250-AC)** running **Windows 11 ARM64**:

1. **Interrupt-driven Touch (`nt36532spi` + TLMM GPIO 39 `GpioInt`)** — replaces continuous 20 ms idle SPI polling with hardware edge interrupts while keeping automatic polling fallback on older DSDTs.
2. **Magnetic Hall Cover Sensor (`pipahall` + TLMM GPIO 110)** — native Windows Power Manager lid switch (`GUID_DEVICE_LID`) for magnetic folio cover sleep/wake.
3. **Qualcomm SLPI / SSC Sensors (`qcSensors8250` + `qcsubsys8250` + `qcpil8250`)** — Auto-Rotation (accelerometer/gyroscope) and Ambient Light Sensor (ALS) via the Hexagon SLPI sensor island.

---

## 0. Mandatory Safety Rules

1. **Always test new UEFI images with `fastboot boot` first** (never `fastboot flash` before full verification):
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
   Build UEFI DSDT with `--pipa-spi4 --pipa-touch-irq --pipa-hall` (alongside your existing flags).
2. **Never install raw Kona `qcslpi8250.mbn`**:
   - Qualcomm Kona BSP's `Extensions\Subsystems\Sensors\qcslpi8250.mbn` uses Kona MTP signing and will fail Xiaomi `pipa` TrustZone PIL authentication.
   - `phase15_sensors.ps1` refuses to stage any `qcslpi8250.mbn` whose SHA-256 matches Kona's original binary. Always squash Xiaomi's `slpi.mdt` from stock `NON-HLOS.bin` and re-sign `qcsubsys_ext_scss8250.cat` before passing `-IncludeSlpiExt`.
3. **Never commit proprietary binaries** (`.mbn`, `.bin`, `.so*`, `.cat`, `.sys`, `.pfx`) into `woa-pipa/`. Keep `kona_bsp/`, `pipa_firmware/`, `artifacts/`, and `staged_drivers/` outside the repository.
4. **Snapshot & Rollback**:
   - `phase15_sensors.ps1` snapshots the entire `Windows\System32\config` directory before touching offline hives (`LAST_CONFIG_SNAPSHOT.txt`). To roll back, enter UEFI Mass Storage mode and run `scripts\windows\RUN_PHASE5_UNDO2.bat`.

---

## 1. Interrupt-Driven Touch (`nt36532spi` + GPIO 39 `GpioInt`)

### 1.1 Hardware & ACPI Contract (`--pipa-touch-irq`)

Source: `ref_linux/sm8250-xiaomi-pipa-pipamainline.dts` (`&spi4` / `touchscreen@0`):
- Controller: Novatek NT36532 on `QUP0 SE4` (`\_SB.SPI4`, `ACPI\QCOM250F`, MMIO `0x00990000`, GENI GSIV `0x27D`).
- Touch IRQ: `novatek,irq-gpio = <&tlmm 39 0x2001>;` (`IRQF_TRIGGER_RISING | IRQF_ONESHOT`).
- ACPI `_CRS` addition (`make_pipa_k.py --pipa-touch-irq`):
  - Appends `GpioInt(Edge, ActiveHigh, Exclusive, PullDefault, 0, "\\_SB.GIO0", 0, ResourceConsumer) { 39 }` alongside the existing `Memory32Fixed(0x990000, 0x4000)` and `Interrupt(0x27D)`.
  - Adds `\_SB.GIO0` to `\_SB.SPI4._DEP` so `qcgpio8250` starts before `nt36532spi` connects GPIO 39.

### 1.2 Driver Behavior (`drivers/nt36532spi/nt36532spi.c`)

- **Resource filtering**: Skips GENI SE4's level-triggered controller GSIV (`0x27D`) and binds the GPIO 39 `CmResourceTypeInterrupt` via `WdfInterruptCreate` (`PassiveHandling = TRUE` with DIRQL-safe fallback).
- **True IRQ-driven mode**:
  - `NtIrqIsr` gates on `irqEnabled` and queues `NtIrqWorkItem` (`PASSIVE_LEVEL`), which acquires `ioLock` and immediately reads the Novatek event buffer and emits the HID touch report.
  - Once the first hardware IRQ arrives (`irqActiveSeen = TRUE`), `NtPoll` drops from aggressive polling to a **1 Hz (1000 ms) idle ESD/heartbeat watchdog** and a **50 ms lift safety net** (only fires if contacts are down and no IRQ arrived for >40 ms).
  - Before the first IRQ arrives (e.g., if GPIO 39 is wired in DSDT but not yet firing), a gentle 100 ms idle / 15 ms active fallback keeps touch usable.
- **Backwards-compatible polling fallback**:
  - If `GpioInt` is absent from `_CRS` (older DSDT without `--pipa-touch-irq`) or if `Services\nt36532spi\Parameters\PollFallbackOnly = 1`, the driver runs pure timer polling (10 ms active / 20 ms idle).
- **Clean D0/D3 & Display-Off Quiesce**:
  - Both `NtD0Exit` and `PowerMonitorOff` atomically clear `irqEnabled = 0`, emit `tip=0` lift reports for any down contacts under `ioLock`, stop `c->poll`, and flush `c->bringUpWork`. `NtIrqWorkItem` verifies `started && !displayOff && fwOk && se != NULL && irqEnabled` under `ioLock` so zero SPI MMIO occurs after D0 exit or unmap.

---

## 2. Magnetic Hall Cover Sensor (`pipahall` + GPIO 110)

### 2.1 Hardware & ACPI Contract (`--pipa-hall`)

Source: `ref_linux/sm8250-xiaomi-pipa-pipamainline.dts` (`gpio-keys` / `event-hall-sensor`):
- Pin: `TLMM GPIO 110` (`hall_sensor_default`: `function = "gpio"`, `drive-strength = <2>`, `bias-pull-up`).
- Polarity: `GPIO_ACTIVE_LOW` (`0` = magnet near / cover closed, `1` = magnet away / cover open).
- Debounce: `15 ms`, `wakeup-source`, `SW_LID`.

Instead of fragile binary-AML `_AEI`/`_EVT` + `GeneralPurposeIo` OpRegion patching on `\_SB.GIO0`, `pipa` uses a minimal KMDF driver ([`drivers/pipahall/pipahall.c`](../drivers/pipahall/pipahall.c)) binding to **`ACPI\PIPA0C0D`** (`\_SB.HALL`):
- `_HID`: `"PIPA0C0D"`, `_UID`: `0`, `_DEP`: `{ \_SB.GIO0 }`, `_STA`: `0x0F`
- `_CRS`:
  - `GpioInt(Edge, ActiveBoth, ExclusiveAndWake, PullUp, 1500, "\\_SB.GIO0", 0, ResourceConsumer) { 110 }`
  - `GpioIo(Exclusive, PullUp, 0, 1500, IoRestrictionInputOnly, "\\_SB.GIO0", 0, ResourceConsumer) { 110 }`

### 2.2 Windows Power Manager Integration

- `pipahall.sys` publishes **`GUID_DEVICE_LID`** (`{4AFA3D52-74A7-11d0-be5e-00A0C9062857}`) and services `IOCTL_GET_SYS_BUTTON_CAPS` (`SYS_BUTTON_LID`) and `IOCTL_GET_SYS_BUTTON_EVENT` (`SYS_BUTTON_LID_INITIAL` / `SYS_BUTTON_LID_CHANGED` + `SYS_BUTTON_LID_OPEN` / `SYS_BUTTON_LID_CLOSED`).
- Windows Power Manager opens `GUID_DEVICE_LID` automatically and honors **"Choose what closing the lid does"** in Control Panel / Power Options.
- On every GPIO 110 edge interrupt, `pipahall` runs a software debounce timer (`DebounceMs`, default `15 ms`), reads the settled pin level via `IOCTL_GPIO_READ_PINS`, logs transitions, and updates live diagnostics under `HKLM\SYSTEM\CurrentControlSet\Services\pipahall\Parameters\Status` (`LidOpen`, `RawPin`, `IrqCount`, `ChangeCount`, `EnableLidEvent`, `LastGpioStatus`).
- **Safe bring-up toggle**: Set `EnableLidEvent = 0` (`phase15_sensors.ps1 -EnableLidEvent 0`) to verify GPIO 110 interrupts and open/closed polarity in `Status` without triggering Windows sleep while testing.

---

## 3. Qualcomm SLPI / SSC Sensor Stack (Auto-Rotation Accel/Gyro + ALS)

### 3.1 Architecture & Memory Map on `pipa`

On SM8250, the physical IMU (accelerometer + gyroscope) and ambient light sensor (ALS) are wired to the **SSC (Sensors SubSystem) / SLPI Hexagon DSP** rather than an APPS QUP I2C bus.

| Layer | `pipa` Hardware / Memory Detail | ACPI / PnP ID | Driver Package (`kona_bsp` / Staged) |
|---|---|---|---|
| **SLPI Reserved RAM** | `slpi_mem @ 0x88C00000`, size `0x02F00000` (`0x88C00000..0x8BB00000`, inside UEFI `"PIL Reserved"` `0x86200000..0x92700000`) | — | UEFI `MemoryMapLib.c` + PIL registry override |
| **PIL Loader** | TZ PIL authentication (`qcpil8250.sys`) | `ACPI\QCOM251B` | `Drivers\SOC\HexagonLoader\qcpil8250.inf` |
| **SCSS / SLPI Subsystem** | Boots SLPI ELF (`qcslpi8250.mbn`) + `RSCS.bin` + `SDSP/*.so*` | `ACPI\QCOM2521` | `Drivers\Subsystems\CombinedSubsystem\qcsubsys8250.inf` + **`staged_drivers\sensors_pipa\qcsubsys_ext_scss8250.inf`** |
| **PDR & TFTP FS** | Protection Domain Registry + Remote FS for sensor registry | `ACPI\QCOM2521` deps | `Drivers\Subsystems\ProtectionDomainServiceRegistry\qcpdsr.inf`, `Drivers\SOC\Transports\QcTftpKmdf.inf` |
| **FastRPC (`sdsprpc`)** | HLOS <-> SLPI RPC transport | `ACPI\QCOM2560` | `Drivers\Audio\RPC\ADSPRPC\qcadsprpc8250.inf` |
| **Sensors UMDF Driver** | `qcSensors8250.dll` + `libsdsprpc.dll` (UMDF 2.15 + `SensorsCx0102`) | `ACPI\QCOM256C` | `Drivers\Sensors\SSC\qcSensors8250.inf` |
| **Sensor Registry Config** | `sns_reg_config`, `default_sensors.json`, sensor JSONs | `ACPI\VEN_QCOM&DEV_259F`, `DEV_25A0` | `Extensions\Sensors\MTP\qcSensorsConfig8250.inf` (baseline) |

> [!IMPORTANT]
> **Critical Kona vs `pipa` Memory Map Mismatch**:
> - Kona BSP's `qcpilEXT8250.inf` defaults `SubsystemLoad\SLPI\MemoryAddress` to **`0x97300000`** and `qcsubsys_ext_scss8250.inf` defaults `MemoryReservation` to **`0x01400000`** (20 MB).
> - On `pipa` (`ref_linux/sm8250-xiaomi-pipa-pipamainline.dts`), `slpi_mem` is **`0x88C00000`** with size **`0x02F00000`** (47 MB).
> - `phase15_sensors.ps1` automatically overrides `ACPI\QCOM251B\...\Device Parameters\SubsystemLoad\SLPI` to `MemoryAddress = 0x88C00000`, `MemoryReservation = 0x02F00000`, `MemoryAlignment = 0x00100000`.

### 3.2 Preparing Xiaomi-Signed SLPI Firmware (`staged_drivers\sensors_pipa`)

Just like ADSP (`qcadsp8250.mbn`), raw Kona `qcslpi8250.mbn` fails TrustZone PIL verification on retail `pipa`. To prepare Xiaomi-signed SLPI:

1. Extract `slpi.mdt` and `slpi.b00..slpi.bNN` from stock Xiaomi `pipa` `NON-HLOS.bin` (FAT `image/` directory) into `<woa-root>/pipa_firmware/slpi/`.
2. Copy `kona_bsp/Extensions/Subsystems/Sensors/` into `<woa-root>/staged_drivers/sensors_pipa/`.
3. Squash `pipa_firmware/slpi/slpi.mdt` into `staged_drivers/sensors_pipa/qcslpi8250.mbn` using `scripts/pil_squash.py`:
   ```bash
   python3 -B scripts/pil_squash.py ../pipa_firmware/slpi/slpi.mdt ../staged_drivers/sensors_pipa/qcslpi8250.mbn
   ```
4. Re-generate and test-sign `qcsubsys_ext_scss8250.cat` on Windows with `Inf2Cat.exe /os:10_VB_ARM64` + `signtool.exe` using `pipa_test_cert.pfx` (same flow as `resign_adsp_ext_win.ps1`).
5. **Sensor JSON Calibration Note**: `Extensions\Sensors\MTP\qcSensorsConfig8250.inf` supplies the Kona MTP baseline JSONs (`lsm6dso`, `ak991x`, `tmd2725`). If `pipa`'s SLPI sensor daemon logs missing registry entries for `pipa`'s board-specific IMU/ALS part numbers, replace the JSONs with those extracted from `pipa`'s Android `/vendor/etc/sensors/config/` and `/mnt/vendor/persist/sensors/registry/` and re-sign `qcSensorsConfig8250.cat`.

---

## 4. Offline Deployment & Verification (`phase15_sensors.ps1`)

Boot the tablet into **UEFI Mass Storage mode**, connect USB to your Windows host, and run [`scripts/windows/phase15_sensors.ps1`](../scripts/windows/phase15_sensors.ps1) as Administrator:

```powershell
# Stage Touch IRQ (nt36532spi) + Hall Lid (pipahall) + Kona SLPI/Sensors base stack:
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts\windows\phase15_sensors.ps1 -Mode StageAll

# Stage only Hall lid driver in telemetry-only mode (safe first test, will not sleep on magnet):
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts\windows\phase15_sensors.ps1 -Mode HallOnly -EnableLidEvent 0

# Stage Xiaomi-signed SLPI extension once staged_drivers\sensors_pipa is prepared:
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts\windows\phase15_sensors.ps1 -Mode SensorsOnly -IncludeSlpiExt

# Collect offline registry status and C:\woa_pipa_check\sensors_diag.txt from tablet:
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts\windows\phase15_sensors.ps1 -Mode Dump
```

### Verification Checklist on Windows

1. **Touch IRQ (`nt36532spi`)**:
   - In kernel debug output (`DbgView` / WinDbg), verify:
     - `nt365: connected touch IRQ vec=... passive=1`
     - `nt365: touch GPIO IRQ active - switching to interrupt-driven mode (1 Hz watchdog)`
     - `nt365: hb[IRQ]: polls=10 ... irqs=<nonzero>` (idle polls drop from ~500/10 s to ~10/10 s).
   - Toggle display off/on via power button; verify `display off: touch quiesced` and `display wake: touch resumed (irq=1)` with no stuck contacts.
2. **Hall Cover Sensor (`pipahall`)**:
   - Bring a magnet near the Hall sensor edge of the tablet; check `C:\woa_pipa_check\sensors_diag.txt` or:
     ```bat
     reg query "HKLM\SYSTEM\CurrentControlSet\Services\pipahall\Parameters\Status"
     ```
   - Confirm `RawPin` toggles `0x1` (open) <-> `0x0` (closed), `LidOpen` toggles `0x1` <-> `0x0`, and `IrqCount` / `ChangeCount` increment.
   - With `EnableLidEvent = 1`, closing the magnetic cover triggers the configured Windows lid action (sleep/screen off), and opening wakes the tablet.
3. **Sensors (`qcSensors8250` / SLPI)**:
   - Run `C:\woa_pipa_check\dump_sensors.cmd` and inspect `C:\woa_pipa_check\sensors_diag.txt`.
   - Confirm `ACPI\QCOM2521` (SCSS/SLPI) and `ACPI\QCOM256C` (`Qualcomm(R) All-Ways Aware(TM) Sensor Platform Device`) are `Started` with no Code 10/43 errors.
   - Confirm Windows Settings -> **System -> Display -> Rotation lock** becomes interactive and rotating the tablet rotates the display, and **Brightness -> Change brightness automatically when lighting changes** appears when ALS reports samples.

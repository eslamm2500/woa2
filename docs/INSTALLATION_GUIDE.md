# Easy Step-by-Step Installation Guide — Windows 11 ARM64 on Xiaomi Pad 6 (`pipa`)

This guide walks you through installing **Windows 11 Pro ARM64** on the **Xiaomi Pad 6 (`pipa`, Snapdragon 870 / SM8250-AC)** across all **128 GB, 256 GB, and 512 GB** storage variants, using either a **Linux PC** (recommended one-pass flow) or a **Windows PC**.

> [!CAUTION]
> **Mandatory Safety Rules — Read Before Starting**
> 1. **Always test UEFI with `fastboot boot` first** (`fastboot boot Mu-pipa-qpep8250.img`). Never flash `boot_a` until Windows boots cleanly across cold reboots and you have a verified `boot_a` backup.
> 2. **Never click "Initialize Disk" or "Format"** if Windows prompts you when the tablet connects in USB Mass Storage mode.
> 3. **Never touch protected partitions** (`persist`, `persistbak`, `modem_a`/`b`, `modemst1`/`2`, `fsc`, `fsg`, `xbl*`, `abl*`, `super`, `misc`, `metadata`, `frp`, `keystore`). Only `userdata` (during partitioning) and the new `esp` + `win` partitions are modified.
> 4. **Never install `PPMSettings-8250Profiles.wd.ppkg`** (causes unrecoverable `CRITICAL_PROCESS_DIED`) or incompatible Kona BSP drivers (`qcspi8250`, `qcwlan8250`, `qcuart8250`, `qcbtfmuart8250`).
> 5. **Stay on Windows 11 ARM64 22621 / 23H2** (recommended baseline for Kona BSP driver compatibility).

---

## Prerequisites

Gather these items in a local workspace folder outside `woa-pipa/` (for example `/path/to/woa/` or `C:\woa\`):

1. **Unlocked Bootloader** on Xiaomi Pad 6 (`pipa`) + `adb` / `fastboot` (`platform-tools`).
2. **Windows 11 Pro ARM64 `install.wim` / `install_pro.wim`** (build **22621 / 23H2** recommended).
3. **UEFI Images & Signed ARM64 Drivers/Tools** — either:
   - **Download from GitHub Actions CI**:
     - `pipa-uefi-images` (`Mu-pipa-qpep8250.img`, `Mu-pipa-automsc.img`, `Mu-pipa-pcie-dbg.img`, `pipa_k-DSDT.aml`, `MD5SUMS.txt`) from [`.github/workflows/build-uefi.yml`](../.github/workflows/build-uefi.yml).
     - `pipa-drivers-arm64` (all **11 custom ARM64 drivers**, all **3 ARM64 user-mode tools** under `tools/`, plus `pipa_test_cert.cer` and `pipa_test_cert.pfx` password `pipa`) from [`.github/workflows/qcpep8250-arm64.yml`](../.github/workflows/qcpep8250-arm64.yml).
   - **Or build locally on Windows** (VS 2022 + ARM64 C++ + WDK, zero GitHub dependency):
     Run [`scripts/windows/RUN_BUILD_ALL_LOCAL.bat`](../scripts/windows/RUN_BUILD_ALL_LOCAL.bat) (wraps [`build_all_local.ps1`](../scripts/windows/build_all_local.ps1)).
4. **User-supplied Qualcomm & Xiaomi firmware** (never committed to Git):
   - **WOA-Project Kona BSP** extracted to `kona_bsp/` (containing `Drivers/` and `Extensions/`).
   - **Xiaomi `pipa` firmware** in `pipa_firmware/` (or stock HyperOS fastboot ROM `pipa_global_images_*.tgz` so the staging scripts can extract `NON-HLOS.bin` automatically):
     - Touch (`nt36532_csot.bin`, `nt36532_tianma.bin`), Bluetooth (`htbtfw20.tlv`, `htnv20.bin`), GPU/Venus (`a650_zap.*`, `venus.*`), Audio (`adsp.*`, `aw882xx_acf.bin`), and CDSP/SLPI/NPU (`cdsp.*`, `slpi.*`, `npu.*`).

Verify downloaded CI artifacts before starting:
```bash
md5sum -c MD5SUMS.txt
```

### Storage Layout Reference (4096-byte UFS LUN0 sectors)

Both the Linux installer and Windows scripts (`pipa_disk_lib.ps1`) detect **128 GB, 256 GB, and 512 GB** variants dynamically by GPT name (`esp` / `win`) and type GUID:

| Variant | Typical LUN0 (`sda`) Size | `esp` (FAT32, 1 MiB aligned) | `win` (Single-OS `replace-userdata`) | `win` (Dual-Boot `split-userdata`) |
|---|---:|---:|---:|---:|
| **128 GB** | ~115–125 GB | `512`–`1024 MiB` | Remainder (~104–112 GiB) | e.g. `48–64 GiB` (keep `>= 8 GiB` Android) |
| **256 GB** | ~253.46 GB | `1024 MiB` | Remainder (~224.7 GiB) | e.g. `96–128 GiB` |
| **512 GB** | ~490–510 GB | `1024 MiB` | Remainder (~455–475 GiB) | e.g. `192–256 GiB` |

---

## Step 1 — Back Up Partitions & Install Windows 11 ARM64

### 1.1 Back Up Critical Partitions First
- **Windows PC (in TWRP/recovery)**: Run [`scripts/windows/RUN_PHASE0B.bat`](../scripts/windows/RUN_PHASE0B.bat) (`phase0b_verify.ps1`) to dump all LUN GPT tables and back up + MD5-verify every partition `<= 512 MiB` (including `boot_a`, `persist`, `modem*`, `fsc`, `fsg`).
- **Linux PC**: Save `sgdisk --backup=gpt_sda.bin /dev/sdX` and copy `/dev/block/by-name/{boot_a,boot_b,persist,persistbak,modemst1,modemst2,fsc,fsg}` off-device.

### 1.2 Boot into UEFI USB Mass Storage Mode
Put the tablet in fastboot mode (hold **Volume Down + Power**) and run:
```bash
fastboot boot /path/to/ci_artifacts/pipa-uefi-images/Mu-pipa-automsc.img
```
The tablet exports its full UFS LUN0 (`/dev/sdX` on Linux, 4K-sector USB disk on Windows). *(Press **Volume Up** on the tablet when you want to reboot out of Mass Storage.)*

### 1.3 Partition & Apply Windows 11 ARM64

#### Option A — Linux Host (Recommended, supports 128/256/512 GB)
First preview safely (read-only `--dry-run` is the default):
```bash
python3 -B scripts/linux/install_woa_pipa.py --device /dev/sdX --mode inspect-only
```
Then apply Windows (`--mode replace-userdata` for Windows-only, or `--mode split-userdata --win-size 96G` for dual-boot):
```bash
sudo python3 -B scripts/linux/install_woa_pipa.py \
  --device /dev/sdX \
  --mode replace-userdata \
  --esp-mib 1024 \
  --wim /path/to/install_pro.wim \
  --apply
```
*(Full Linux options: [`scripts/linux/README.md`](../scripts/linux/README.md).)*

#### Option B — Windows Host
1. If starting from stock Android `userdata`, create the `esp` (FAT32, `>= 260 MiB`, default `1024 MiB`) and `win` (NTFS) GPT partitions first.
2. Edit the placeholder account password in [`scripts/windows/unattend.xml`](../scripts/windows/unattend.xml) before deploying.
3. Run [`scripts/windows/RUN_PHASE2_INSTALL.bat`](../scripts/windows/RUN_PHASE2_INSTALL.bat) as Administrator (uses `pipa_disk_lib.ps1` + `phase2_install.ps1` to format `esp`/`win` after typed `YES`, apply `install_pro.wim`, write `unattend.xml`, and configure BCD with `testsigning` + `IgnoreAllFailures`).

---

## Step 2 — Prepare Xiaomi-Signed SoC Firmware Packages (Local)

Retail Xiaomi Pad 6 TrustZone rejects Qualcomm Kona-signed firmware blobs. Run these three Python scripts (on Linux or Windows Python 3) against your local `pipa_firmware/` and `kona_bsp/` to squash Xiaomi-signed `.mbn` payloads into `staged_drivers/`:

```bash
# 1. Adreno 650 GPU (a650_zap -> qcdxkmsuc8250.mbn) + Venus (venus -> qcvss8250.mbn) + GPU _DEPs
python3 scripts/prepare_pipa_gpu_driver.py --woa-root /path/to/woa

# 2. Hexagon 698 CDSP AI (cdsp -> qccdsp8250.mbn) + Venus + optional SLPI/NPU + 18 Kona SoC packages
python3 scripts/prepare_pipa_cdsp_video_driver.py --woa-root /path/to/woa

# 3. ADSP Audio (adsp -> qcadsp8250.mbn, MemoryReservation=0x2500000) + AW88261 aw882xx_acf.bin
python3 scripts/prepare_pipa_audio_driver.py --woa-root /path/to/woa
```

> [!IMPORTANT]
> **Re-signing Modified Extension Catalogs (`.cat`)**:
> Because `qcdx8250_pipa`, `cdsp_video_pipa/cdsp_ext`, and `audio_pipa` replace Qualcomm `.mbn` files with Xiaomi-signed ELFs, run their generated `resign_*_win.ps1` scripts on a Windows PC with WDK (`Inf2Cat.exe` + `signtool.exe`) and `pipa_test_cert.pfx` (password `pipa`) before installing those 3 packages:
> - `staged_drivers\qcdx8250_pipa\resign_qcdx8250_win.ps1`
> - `staged_drivers\cdsp_video_pipa\resign_cdsp_video_win.ps1`
> - `staged_drivers\audio_pipa\resign_adsp_ext_win.ps1`

---

## Step 3 — One-Pass Offline Driver & Tool Staging (UEFI Mass Storage)

With the tablet in UEFI Mass Storage mode (`fastboot boot Mu-pipa-automsc.img`), stage all drivers, firmware, `unattend.xml`, and user-mode tools **before** first boot so Windows never binds NULL drivers to raw ACPI nodes.

### Option A — Linux One-Pass Stager (Recommended)
Mount the tablet's NTFS `win` partition (e.g., `/mnt/pipa_win`), preview with `--dry-run`, then run with `--apply`:

```bash
python3 scripts/linux/stage_drivers_offline.py \
  --win-root /mnt/pipa_win \
  --artifacts-dir /path/to/woa/ci_artifacts \
  --staged-dir /path/to/woa/staged_drivers \
  --kona-root /path/to/woa/kona_bsp \
  --firmware-dir /path/to/woa/pipa_firmware \
  --all --tools-autostart --apply
```

What `--all --tools-autostart` stages in one pass:
- All **11 custom ARM64 drivers** (`qcpep8250`, `ktz8866`, `nt36532spi`, `pipahall`, `pipapwr`, `pipabt`, `pipagpu`, `pipaamp`, `pipabatt`, `pipausbc`, `pipafg`),
- All Kona base, Type-C/USB, Audio, GPU `_DEP`, and SoC/FastRPC/CDSP driver packages (automatically blocking unsafe `PPMSettings-8250Profiles.wd.ppkg`, `qcspi8250`, `qcwlan8250`, `qcuart8250`, `qcbtfmuart8250`),
- Staged Xiaomi-signed `qcdx8250_pipa`, `cdsp_video_pipa`, `audio_pipa`, and QCA6390 ARM64 Wi-Fi (if placed in `staged_drivers/qca6390_wifi_arm64/`),
- Firmware blobs into `Windows\System32\drivers\` (touch, BT, GPU Zap, `aw882xx_acf.bin`),
- ARM64 user-mode tools (`pipa-control.exe`, `pipa-brightness.exe`, `pipa-audio-sync.exe`) into `C:\pipa-tools\` with a Windows logon task for `pipa-control.exe`,
- Offline `pipa_test_cert.cer` trust + `Windows\Panther\unattend.xml` + diagnostic dump scripts.

Unmount `/mnt/pipa_win` cleanly (`sudo umount /mnt/pipa_win && sync`) before rebooting the tablet.

### Option B — Windows Phase Scripts (Modular)
While the tablet is in UEFI Mass Storage mode, run as Administrator in order:
1. **Base Kona + custom drivers**: `scripts\windows\RUN_PHASE5_BATCH_BASE.bat`
2. **GPU `_DEP`s & Adreno 650**: `RUN_PHASE11_STAGE3_DEPS.bat` -> `RUN_PHASE11_STAGE4_GPU.bat` (see [`docs/GPU_BRINGUP_GUIDE.md`](GPU_BRINGUP_GUIDE.md))
3. **USB-C & Battery**: `RUN_PHASE12_TYPEC_BATTERY.bat` (see [`docs/TYPEC_BATTERY_GUIDE.md`](TYPEC_BATTERY_GUIDE.md))
4. **Wi-Fi (QCA6390 PCIe0)**: `RUN_PHASE13_WIFI.bat` (see [`docs/WIFI_BRINGUP_GUIDE.md`](WIFI_BRINGUP_GUIDE.md))
5. **Audio (ADSP + AW88261)**: `RUN_PHASE14_AUDIO.bat` (see [`docs/AUDIO_BRINGUP_GUIDE.md`](AUDIO_BRINGUP_GUIDE.md))
6. **Sensors & Hall Lid**: `scripts\windows\phase15_sensors.ps1` (see [`docs/SENSORS_HALL_GUIDE.md`](SENSORS_HALL_GUIDE.md))
7. **Hexagon 698 CDSP / Venus Video / SoC**: `RUN_PHASE16_SOC_AI_VIDEO.bat` (see [`docs/SOC_AI_VIDEO_GUIDE.md`](SOC_AI_VIDEO_GUIDE.md))
8. **fTPM / Camera / NFC (optional)**: `scripts\windows\phase17_ftpm_cam_nfc.ps1` (see [`docs/FTPM_CAMERA_NFC_GUIDE.md`](FTPM_CAMERA_NFC_GUIDE.md))

---

## Step 4 — First Boot (Test Before Flashing!)

Reboot the tablet to fastboot and **temporarily boot** the production UEFI image:

```bash
fastboot boot /path/to/ci_artifacts/pipa-uefi-images/Mu-pipa-qpep8250.img
```

- Wait for Windows `specialize` and first logon (`unattend.xml` installs staged drivers and creates logs under `C:\pipa-logs\`).
- Let the tablet complete one clean reboot and verify Display, Touch, Backlight, Wi-Fi, Bluetooth, Audio, and Battery.
- **Only after full stability is confirmed** (and your `boot_a` backup is safely stored off-device), you may optionally flash `boot_a` using `scripts\windows\RUN_PHASE6_FLASH_UEFI.bat` (or `fastboot flash boot_a Mu-pipa-qpep8250.img`). Restore anytime with `RUN_PHASE6_RESTORE_BOOT_A.bat`.

---

## Step 5 — On-Tablet Setup, Verification & Safe Opt-In Knobs

### 5.1 Launch `pipa-control.exe` (Unified Tray Control Center)
Run `C:\pipa-tools\pipa-control.exe` (or install autostart with `tools\pipa-control\install_pipa_control.ps1`):
- Backlight slider + native Windows Quick Settings brightness sync + optional **Auto-Brightness (ALS)**,
- Display refresh rate switcher (**60 / 120 / 144 Hz**) + **Auto AC/Battery Profile**,
- **Speaker EQ Profile** submenu (`Music` / `MMI / Flat` / `Voice / Rx` via `pipaamp`),
- **80% Battery Charge Limit** toggle (`pipabatt`),
- **CPU EPSS Power Profile** (**Eco / Balanced / Turbo**),
- **Hardware Telemetry...** live 2-second monitor (TSENS SoC temps, battery wattage, subsystem health).

### 5.2 Run On-Device Verification & Diagnostics
Run these directly on the booted Xiaomi Pad 6:
- **Full one-click diagnostic ZIP**: [`scripts/windows/RUN_COLLECT_PIPA_DIAG.bat`](../scripts/windows/RUN_COLLECT_PIPA_DIAG.bat) -> creates `C:\pipa-logs\pipa-diag-YYYYMMDD-HHMMSS.zip` with PnP problems, all 11 driver registry dumps, event logs, hardware snapshots, and minidumps.
- **CPU / CDSP AI / Venus Video check**: `scripts\windows\RUN_PHASE16_SOC_AI_VIDEO.bat -Mode VerifyOnline`
- **Wi-Fi / PCIe0 / BT check**: [`scripts/windows/RUN_PHASE13_WIFI_DIAG.bat`](../scripts/windows/RUN_PHASE13_WIFI_DIAG.bat)
- **fTPM / Camera / NFC check**: `scripts\windows\phase17_ftpm_cam_nfc.ps1 -Mode VerifyOnline`

### 5.3 Safe Opt-In Registry Knobs (Default `0` / Safe)
Advanced features default to safe values so initial boot never hangs or over-drives hardware. Enable individually once base boot is stable:

| Feature | Registry Path (`HKLM\SYSTEM\CurrentControlSet\...`) | Value Name | Default -> Opt-In |
|---|---|---|---|
| **3-Cluster EPSS CPU DVFS** | `Services\qcpep8250\Parameters` (or `qcpep`) | `CpuPerformanceEnable` | `0` -> `1` |
| **EPSS Power Profile** | `Services\qcpep8250\Parameters` | `CpuPerfProfile` | `1` (`0`=Eco, `1`=Balanced, `2`=Turbo) |
| **Double-Tap to Wake (DT2W)** | `Services\nt36532spi\Parameters` | `EnableDt2w` | `0` -> `1` |
| **BQ2597x Fast-Charge Pump** | `Services\pipabatt\Parameters` | `EnableFastChargePump` *(telemetry: `ChgPumpEnabled`)* | `0` -> `1` |
| **UFS F/D-State Power Gating** | `Services\qcpep8250\Parameters` | `UfsFStateGating` / `UfsDStateControl` | `0` -> `1` |
| **CPU PSCI Idle / S0ix** | `Services\qcpep8250\Parameters` | `CpuIdleEnable` / `CpuPlatformIdleEnable` | `0` -> `1` |

---

## Troubleshooting Quick-Reference

| Symptom | Likely Cause | Fix |
|---|---|---|
| **ACPI device stuck with no driver ("NULL driver")** | Device was enumerated on first boot before its INF was staged | Stage the driver, then set `ConfigFlags = 0x20` (`CONFIGFLAG_REINSTALL`) on the device under `HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\<HID>\<INST>` (or run the relevant phase script) and reboot |
| **BSOD / Recovery boot loop after driver change** | Bad driver or registry tweak | Boot `Mu-pipa-automsc.img` -> restore the last `System32\config` snapshot (`LAST_CONFIG_SNAPSHOT.txt` / `RUN_PHASE5_UNDO2.bat` / `pipa-offline-backup-*`) |
| **Unrecoverable `CRITICAL_PROCESS_DIED`** | `PPMSettings-8250Profiles.wd.ppkg` was installed | Delete it from `Windows\Provisioning\Packages\` in Mass Storage mode and restore registry (or reapply `install_pro.wim`) |
| **No boot device / BCD `0xc000000e` or `0xc0000225`** | `esp` too small for 4K FAT32 or mismatched BCD GUIDs | Ensure `esp >= 260 MiB` FAT32 (type `c12a7328-f81f-11d2-ba4b-00a0c93ec93b`) and rebuild BCD with `bcdboot` / `install_woa_pipa.py` |
| **PCIe0 / Wi-Fi not enumerating** | Link training or missing QCA6390 ARM64 driver | Boot `Mu-pipa-pcie-dbg.img` via `fastboot boot` to view on-screen `PcieInit:` logs and run `RUN_PHASE13_WIFI_DIAG.bat` |
| **Need live kernel debugger** | Early boot hang before logs exist | Enable KDNET-EEM over USB (`RUN_PHASE9_KD_ON.bat` / `kd_8003_5143.dll`, DBG2 uses `USB0`) |
| **Protected partition warning** | Risk of losing Wi-Fi/BT MACs or calibration | **Never** format, wipe, or repartition `persist` / `persistbak` / `modemst*` |

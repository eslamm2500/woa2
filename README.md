# woa-pipa: Windows 11 ARM64 on Xiaomi Pad 6 (`pipa`)

Complete bring-up drivers, ACPI patches, user-mode utilities, and installation tooling for running **Windows 11 Pro ARM64** on the **Xiaomi Pad 6 (`pipa`, Snapdragon 870 / SM8250-AC)** using [Project Silicium Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI and the [WOA-Project Kona BSP](https://github.com/WOA-Project/windows_silicon_qcom_kona).

> **Quick Start:** Follow the **[Easy Step-by-Step Installation Guide](docs/INSTALLATION_GUIDE.md)** (supports 128 GB, 256 GB, and 512 GB models from Linux or Windows).

> [!WARNING]
> **Experimental Hardware Bring-Up**
> - Always **back up critical partitions** (`boot_a`, `persist`, `modem*`, `fsc`, `fsg`, GPT) before making changes.
> - Always test UEFI images with **`fastboot boot`** before ever flashing `boot_a`.
> - **Never install `PPMSettings-8250Profiles.wd.ppkg`** (causes unrecoverable `CRITICAL_PROCESS_DIED`).
> - **Stay on Windows 11 ARM64 22621 / 23H2** for Kona BSP driver compatibility.
> - No proprietary binaries (`.mbn`, `.sys`, `.wim`, `.img`, Kona BSP) are stored in this repository.

---

## Custom ARM64 Drivers (`drivers/`)

All **11 custom KMDF ARM64 drivers** build automatically via [`.github/workflows/qcpep8250-arm64.yml`](.github/workflows/qcpep8250-arm64.yml) or locally on Windows via [`scripts/windows/RUN_BUILD_ALL_LOCAL.bat`](scripts/windows/RUN_BUILD_ALL_LOCAL.bat):

| Driver | Path | Hardware / Role | Key Capabilities |
|---|---|---|---|
| **QualcommPEP** | [`drivers/qualcommpep/`](drivers/qualcommpep/) | SM8250-AC Platform Extension (`qcpep8250`) | 3-cluster EPSS CPU DVFS (Silver/Gold/Prime 3.19 GHz) + Eco/Balanced/Turbo profiles, AOP QMP (`0x0C300000`) with IPCC doorbell, TSENS0/TSENS1 thermal telemetry + throttle ceiling, safe UFS F/D-state gating, CPU PSCI idle, BWMON, GPUCC/DISPCC/VIDEOCC/CAMCC clocks & GDSCs |
| **Backlight** | [`drivers/ktz8866/`](drivers/ktz8866/) | Kinetic KTZ8866 (`i2c11:0x11`) | Smooth 11-bit backlight control, native Windows brightness slider bridge (`GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS`), live gamma/ramp config IOCTLs |
| **Touchscreen** | [`drivers/nt36532spi/`](drivers/nt36532spi/) | Novatek NT36532 SPI/HID | 10-point multitouch, GPIO 39 interrupt-driven mode + polling fallback, opt-in Double-Tap to Wake (`EnableDt2w`), configurable palm rejection (`PalmAreaThreshold`) |
| **Hall Cover Lid** | [`drivers/pipahall/`](drivers/pipahall/) | Magnetic Hall sensor (`TLMM GPIO 110`, `ACPI\PIPA0C0D`) | Native Windows `GUID_DEVICE_LID` sleep/wake on magnetic cover close/open |
| **WLAN/BT Power** | [`drivers/pipapwr/`](drivers/pipapwr/) | QCA6390 power & UART6 rail helper | Per-SID APPS SMMU checks, factory `BD_ADDR` parser, UART/IBS sequencing, PCIe0 bring-up support |
| **Bluetooth** | [`drivers/pipabt/`](drivers/pipabt/) | QCA6390 Bluetooth (`UART6`) | Isolated UART6 HCI transport + Xiaomi BT firmware loading (`htbtfw20.tlv`, `htnv20.bin`) |
| **GPU Helper** | [`drivers/pipagpu/`](drivers/pipagpu/) | Adreno 650 / Venus helper (`pipagpu.sys`) | Xiaomi-signed `a650_zap` PAS loader, read-only DISPCC telemetry, Venus PAS probe |
| **Quad Speakers** | [`drivers/pipaamp/`](drivers/pipaamp/) | 4x Awinic AW88261 (`i2c1:0x34..0x37`) | `aw882xx_acf.bin` tuning, `MinVolAtten` speaker protection floor, Speaker EQ / ACF profile switching IOCTLs (`0x806`/`0x807`) |
| **Fast Charging** | [`drivers/pipabatt/`](drivers/pipabatt/) | BQ2597x charge pump (`PIPA2597`) | Smart SoC/temperature taper, 80% Charge Limit + Bypass IOCTLs (`0x804`/`0x805`), 30 s WDT + thermal safety gates (`EnableFastChargePump=0` default) |
| **USB-C Mux / Audio** | [`drivers/pipausbc/`](drivers/pipausbc/) | PS5169 + FSA4480 (`i2c15`/`i2c17`) | Break-before-make USB3/DP Alt-Mode switching, HPD control, USB-C analog audio (`IOCTL_PIPAUSBC_SET_AUDIO_MODE`) with PS5169 safe isolation |
| **Fuel Gauge** | [`drivers/pipafg/`](drivers/pipafg/) | PM8150B SPMI Fuel Gauge | Native Windows battery miniclass, SPMI retry + glitch cache, voltage/current/temperature telemetry |

---

## ARM64 User-Mode Tools (`tools/`)

Built alongside the drivers (zero external non-Windows dependencies, static `/MT` ARM64 Win32):

| Tool | Path | Description |
|---|---|---|
| **`pipa-control.exe`** | [`tools/pipa-control/`](tools/pipa-control/) | Unified tray control center: Backlight slider + ALS Auto-Brightness, 60/120/144 Hz refresh switcher, AC-vs-Battery auto-switching, Speaker EQ submenu, 80% Charge Limit toggle, CPU Eco/Balanced/Turbo selector, and 2 s Live Hardware Telemetry window |
| **`pipa-brightness.exe`** | [`tools/pipa-brightness/`](tools/pipa-brightness/) | Lightweight standalone tray + CLI backlight controller (`\\.\PipaBacklight`) with hotkeys and PowerShell fallback |
| **`pipa-audio-sync.exe`** | [`tools/pipa-audio-sync/`](tools/pipa-audio-sync/) | Core Audio master volume/mute -> AW88261 hardware attenuation bridge (CLI + Windows Service) |

---

## Key Staging, Build & Diagnostic Scripts

| Script | Platform | Purpose |
|---|---|---|
| [`scripts/linux/install_woa_pipa.py`](scripts/linux/install_woa_pipa.py) | Linux | Dynamic 128/256/512 GB 4K-sector GPT partitioner + `wimlib-imagex` Windows 11 ARM64 installer |
| [`scripts/linux/stage_drivers_offline.py`](scripts/linux/stage_drivers_offline.py) | Linux | One-pass offline stager (`--all --tools-autostart`) for all drivers, firmware, `unattend.xml`, and `C:\pipa-tools\` |
| [`scripts/prepare_pipa_gpu_driver.py`](scripts/prepare_pipa_gpu_driver.py) | Linux/Win | Squashes Xiaomi `a650_zap` & `venus` firmware into `staged_drivers/qcdx8250_pipa/` + WDK re-sign script |
| [`scripts/prepare_pipa_cdsp_video_driver.py`](scripts/prepare_pipa_cdsp_video_driver.py) | Linux/Win | Extracts & squashes Xiaomi `cdsp`/`venus`/`slpi`/`npu` firmware + 18 Kona SoC/FastRPC packages |
| [`scripts/prepare_pipa_audio_driver.py`](scripts/prepare_pipa_audio_driver.py) | Linux/Win | Extracts & squashes Xiaomi `adsp` firmware (with `MemoryReservation=0x2500000` patch) + `aw882xx_acf.bin` |
| [`scripts/windows/RUN_BUILD_ALL_LOCAL.bat`](scripts/windows/RUN_BUILD_ALL_LOCAL.bat) | Windows | Local turnkey build + test-sign of all 11 ARM64 drivers and 3 ARM64 tools ([`build_all_local.ps1`](scripts/windows/build_all_local.ps1)) |
| [`scripts/windows/RUN_COLLECT_PIPA_DIAG.bat`](scripts/windows/RUN_COLLECT_PIPA_DIAG.bat) | Windows (Tablet) | One-click diagnostic collector -> `C:\pipa-logs\pipa-diag-*.zip` ([`collect_pipa_diag.ps1`](scripts/windows/collect_pipa_diag.ps1)) |
| [`acpi/make_pipa_k.py`](acpi/make_pipa_k.py) | Linux/Win | Patches Silicium `pipa` DSDT (`QCOM05xx`->`QCOM25xx`, `--pipa-gpu`, `--pipa-audio`, `--pipa-typec`, `--pipa-battery`, `--pipa-pcie`, `--pipa-touch-irq`, `--pipa-hall`, `--pipa-cdsp`, opt-in `--pipa-nfc`/`--pipa-camera`) |

---

## Documentation Index

- **[Installation Guide](docs/INSTALLATION_GUIDE.md)** — Beginner-friendly step-by-step setup (Linux & Windows paths)
- **[GPU & Display Bring-Up](docs/GPU_BRINGUP_GUIDE.md)** — Adreno 650, Dual-DSI 1800x2880 60/120/144 Hz, UEFI GOP handoff
- **[SoC, CPU, CDSP AI & Venus Video](docs/SOC_AI_VIDEO_GUIDE.md)** — All 8 cores (3.19 GHz EPSS), Hexagon 698 CDSP/FastRPC, H.264/HEVC/VP9 decode/encode
- **[Audio Bring-Up](docs/AUDIO_BRINGUP_GUIDE.md)** — Xiaomi ADSP, WCD9380 + DMIC, 4x AW88261 quad speakers & EQ profiles
- **[Wi-Fi & Bluetooth Bring-Up](docs/WIFI_BRINGUP_GUIDE.md)** — QCA6390 PCIe0 Wi-Fi & UART6 Bluetooth + factory `BD_ADDR`
- **[Type-C, DP Alt-Mode & Battery](docs/TYPEC_BATTERY_GUIDE.md)** — PS5169/FSA4480 USB-C, analog audio, PM8150B fuel gauge, BQ2597x fast-charge & 80% limit
- **[Touch, Sensors & Hall Lid](docs/SENSORS_HALL_GUIDE.md)** — GPIO 39 touch IRQ, DT2W, palm rejection, magnetic Hall cover lid, SLPI sensors
- **[fTPM 2.0, Cameras & NFC](docs/FTPM_CAMERA_NFC_GUIDE.md)** — SPU/TrEE/BitLocker prerequisites, `ov13b10` Spectra 380 ISP, `nq@28` NFC pin-mux audit
- **[PEP Findings](docs/PEP_FINDINGS.md)** · **[Roadmap](docs/ROADMAP.md)** · **[Status Log](docs/STATUS_LOG.md)** · **[UEFI Build Notes](uefi/BUILD.md)**

---

## Credits

Project Silicium (Mu-Silicium, Silicium-ACPI), WOA-Project (Kona BSP & Qualcomm ACPI reference definitions), Project Aloha, the XDA `pipa` Windows community, and Microsoft Project Mu.

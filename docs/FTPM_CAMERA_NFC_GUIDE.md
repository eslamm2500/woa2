# Xiaomi Pad 6 (pipa / SM8250-AC) fTPM 2.0, Cameras & NFC Bring-Up Guide

This guide covers the hardware mapping, firmware/ACPI prerequisites, offline staging, and on-device Windows 11 ARM64 verification for three advanced SM8250-AC subsystems on Xiaomi Pad 6 (`pipa`):

1. **fTPM 2.0 / Security Processor (`SecurityProcessor` / `TrEE` / SPU / SPSS)** — BitLocker & Windows Hello prerequisites
2. **Spectra 380 Cameras (`ov13b10` Rear + Front)** — ISP firmware & sensor bring-up prerequisites
3. **NFC (`nq@28` on `i2c1`)** — hardware pin-mux audit & `pipa` SKU status

---

## 1. fTPM 2.0, SPU/SPSS & TrEE (BitLocker / Windows Hello)

### Hardware & ACPI Inventory (`DSDT.dsl` + `kona_bsp`)
- **fTPM ACPI Markers (`DSDT.dsl:47–50`)**: `Name (TDTV, 0x6654504D)` (`"fTPM"`), `TPMA`, `TCMA`, `TCML` placeholders (populated at boot by UEFI when TrustZone fTPM TA is active and a `TPM2` ACPI table / `ACPI\MSFT0101` node is published).
- **TrEE / Crypto / HDCP (`ACPI\QCOM2532`, `Device (CDI)` / `TREE`)**: Bound by `kona_bsp/Drivers/SOC/TrEE/QcTrEE8250.inf` (`QcTrEE8250.sys`) over `qcscm8250.sys` (`ACPI\QCOM250C`).
- **SPSS (`ACPI\QCOM2599`, `Device (SPSS)`)**: Bound by `qcsubsys8250.inf` (`_DEP = [PEP0, PILC, RPEN]`, MMIO `0x01881028`, IRQ `0x180`).
- **SPU (`ACPI\QCOM2592`, `Device (QCSP)`)**: Bound by `kona_bsp/Drivers/SecurityProcessor/qcsp8250.inf` (`qcsp.sys`, `_DEP = [GLNK, TREE, SPSS]`).

### Retail Firmware Note (`pipa_firmware/spss/`)
- Stock `NON-HLOS.bin` (`pipa_global_images_OS2.0.16.0.UMZMIXM`) contains Xiaomi-signed `spss2p.mdt` + `spss2p.b00..b02` (extracted by `scripts/prepare_pipa_cdsp_video_driver.py` into `pipa_firmware/spss/`), whereas Kona `qcsp8250.inf` ships Qualcomm-signed `spss8250v{1,2}{p,t}.mbn` + `*.sig`.
- Therefore, `phase17_ftpm_cam_nfc.ps1` stages `qcscm8250`, `QcTrEE8250`, `qcglink8250`, and `qcsubsys8250` by default, and gates `qcsp8250.inf` behind `-IncludeSpss` until Xiaomi-signed SPSS + SPU app signatures are matched.
- **BitLocker Safety**: `PreventDeviceEncryption=1` is preserved by default so Windows never auto-encrypts the UFS partition before a recovery key is backed up. Pass `-AllowBitLockerAutoEncrypt` only after `Get-Tpm` reports `TpmPresent=True` and `TpmReady=True`.

---

## 2. Spectra 380 Cameras (`ov13b10` Rear + Front)

### Hardware Inventory (`ref_linux/sm8250-xiaomi-pipa-pipamainline.dts` + `pipa_firmware/misc/`)
- **Rear Wide Camera (`camera_wide`)**: OmniVision **OV13B10** (13 MP)
  - Control bus: `cci0_i2c0` @ `0x10`
  - Clock: `CAM_CC_MCLK0_CLK` @ `19.2 MHz`
  - Reset GPIO: `TLMM GPIO 93` (`GPIO_ACTIVE_LOW`)
  - Regulators: `AVDD = camera_wide_vana` (`TLMM GPIO 31`, 2.8 V fixed), `DVDD = vreg_l3c_1p2` (1.2 V), `DOVDD = vreg_l1c_1p8` (1.8 V)
  - Data interface: MIPI CSI-2 D-PHY 4-lane (`csiphy1`, `560 MHz` link frequency)
- **Spectra 380 ISP (`ACPI\QCOM2528`, `qccamisp8250.inf`)**:
  - Kona BSP ships Qualcomm-signed `Drivers/Camera/ISP/CAMERA_ICP_AAAAAA.elf`.
  - Retail `pipa` ships Xiaomi-signed `pipa_firmware/misc/CAMERA_ICP.elf` (3,888,984 bytes).
- **Bring-Up Prerequisites**:
  1. `camcc` (`0x0AD00000`) clocks/GDSCs (`TITAN_TOP_GDSC`, `CAM_CC_MCLK0_CLK`, `CAM_CC_CAMNOC_AXI_CLK`) enabled in `qcpep8250`.
  2. Replace `CAMERA_ICP_AAAAAA.elf` with Xiaomi-signed `CAMERA_ICP.elf` and re-sign `qccamisp8250.cat` with `pipa_test_cert.pfx` (otherwise retail TrustZone PAS rejects the Qualcomm-signed ICP ELF).
  3. Match `qccamrearsensor_extension8250.inf` / `qccamfrontsensor_extension8250.inf` camera sensor registry tuning binaries to `ov13b10` (rear) and the front sensor module.

---

## 3. NFC (`nq@28` on `i2c1`) & Pin-Mux Audit

### Hardware Audit (`pipa_firmware/dtb/dtbo_dts/dtbo_19.dts` vs `sm8250-xiaomi-pipa-pipamainline.dts`)
- The shared SM8250-AC platform DTBO (`dtbo_19.dts:11077`) defines `nq@28` (`compatible = "qcom,nq-nci"`):
  - I2C address: `0x28` (1 MHz)
  - `nq-irq`: `TLMM GPIO 111` (`0x6f`)
  - `nq-ven`: `TLMM GPIO 83` (`0x53`)
  - `nq-firm`: `TLMM GPIO 110` (`0x6e`)
  - `nq-clkreq`: `PM8150 GPIO 7` (`0x7`)
- **Important `pipa` Tablet SKU Warning**:
  - On Xiaomi Pad 6 (`pipa`), `TLMM GPIO 110` is wired to the **magnetic Hall cover lid sensor** (`event-hall-sensor` -> `ACPI\PIPA0C0D` / `pipahall.sys`), and standard retail Pad 6 SKUs do not populate the NXP NCI NFC controller on `i2c1`.
  - Do **not** drive `GPIO 110` as `nq-firm` on `pipa` or it will conflict with `pipahall.sys`. Use `phase17_ftpm_cam_nfc.ps1 -Mode VerifyOnline` to confirm `PIPA0C0D` status and check whether any Proximity/NFC device is enumerated on your unit.

---

## 4. Usage

### One-Pass Linux Offline Staging (`scripts/linux/stage_drivers_offline.py`)
Stage the full stack (including `pipahall`, `staged_drivers/cdsp_video_pipa/`, and ARM64 user-mode tools `pipa-control.exe` / `pipa-brightness.exe` / `pipa-audio-sync.exe` with optional logon task autostart):

```bash
python3 scripts/linux/stage_drivers_offline.py \
  --win-root /mnt/pipa_win \
  --artifacts-dir /run/media/eslam/linux/woa/ci_artifacts \
  --staged-dir /run/media/eslam/linux/woa/staged_drivers \
  --kona-root /run/media/eslam/linux/woa/kona_bsp \
  --firmware-dir /run/media/eslam/linux/woa/pipa_firmware \
  --all --tools-autostart --apply
```

### Phase 17 Windows Staging & Online Verification (`scripts/windows/phase17_ftpm_cam_nfc.ps1`)
```powershell
# Offline (host Windows PC, tablet in UEFI Mass Storage mode):
.\scripts\windows\phase17_ftpm_cam_nfc.ps1 -Mode StageFtpm
.\scripts\windows\phase17_ftpm_cam_nfc.ps1 -Mode StageCamera

# Online (directly on booted Xiaomi Pad 6 in Windows 11 ARM64):
.\scripts\windows\phase17_ftpm_cam_nfc.ps1 -Mode VerifyOnline
```

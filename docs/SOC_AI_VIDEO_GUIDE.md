# Xiaomi Pad 6 (pipa / SM8250-AC) Full SoC, CPU, Hexagon 698 CDSP (AI), & Venus Video Guide

This guide documents how to prepare, stage, re-sign, and verify all core Snapdragon 870 (SM8250-AC) SoC functions on Windows 11 ARM64 for Xiaomi Pad 6 (`pipa`):

- **All 8 CPU Cores & 3-Cluster EPSS Scaling**: 4x Kryo 585 Silver (`cpu0–3`, up to 1.80 GHz) + 3x Kryo 585 Gold (`cpu4–6`, up to 2.42 GHz) + 1x Kryo 585 Prime (`cpu7`, SM8250-AC 3.19 GHz / `3187200000 Hz`).
- **Hexagon 698 CDSP (Compute DSP / AI Engine)**: Xiaomi-signed `qccdsp8250.mbn` + Kona `qcsubsys_ext_cdsp8250.inf` + FastRPC (`qcadsprpc8250.sys`, `libcdsprpc.dll`, `fastrpc_shell_3`, `libvpp_aie.so`, `libhta_dsp_skel.so`) + optional Xiaomi-signed `qcnpu8250.mbn` (NPU) and `qcslpi8250.mbn` (SLPI).
- **Venus Hardware Video Decode & Encode**: Xiaomi-signed `qcvss8250.mbn` + Kona DXKM Media Foundation Transforms (`qcvidenc*8250.dll` for ARM64 / ARM64X / x86 H.264 & HEVC, plus VP9 decode via `qcdxkm8250.sys`).
- **Core SoC Platform Blocks**: `qcpep8250` (PEP / clocks / GDSCs / ICB / EPSS / AOP QMP), `qcscm8250` (TrustZone SMC), `QcTrEE8250` (Trusted Execution Environment / Crypto / HDCP), `qcsmmu8250` / `qciommu8250`, `qcsyscache8250` (LLCC), `qckmbam8250` (BAM), `qcglink8250` (IPC), `qcpil8250` (PIL), `qcrpen8250`, `qcpdsr` (PDR), `qcadc8250` (PMIC ADC / thermal), and `qcfgbcl8250` (BCL).

---

## 1. Verified Xiaomi-Signed Firmware Map (`pipa` vs Kona MTP)

Retail Xiaomi Pad 6 firmware is authenticated by Xiaomi-fused TrustZone (PAS). Original Qualcomm Kona BSP `.mbn` files fail PAS signature verification on `pipa` and must be replaced with Xiaomi-signed firmware squashed from `NON-HLOS.bin` (stock HyperOS fastboot ROM `pipa_global_images_*.tgz`).

All extracted subsystems from `pipa_global_images_OS2.0.16.0.UMZMIXM` fit inside the UEFI `MemoryMapLib` **PIL Reserved** window (`0x86200000..0x92700000`):

| Subsystem | Split Source (`NON-HLOS.bin`) | Squashed Output | ELF Load Range (`p_paddr`) | Size | Verified SHA-256 |
| --- | --- | --- | --- | --- | --- |
| **CDSP (Hexagon 698 AI)** | `cdsp.mdt` + `.b00..b11` | `cdsp_ext/qccdsp8250.mbn` | `0x87800000..0x88c00000` (20 MiB) | 5,818,132 B | `50b7cdb7063415ecfb62a8e2cc4c850b3a8d163249999396566885c86ba47812` |
| **Venus (Video Dec/Enc)** | `venus.mdt` + `.b00..b19` | `venus_fw/qcvss8250.mbn` | `0x0f500000..0x0f9ff020` (reloc, 5 MiB `video_mem` @ `0x86e00000`) | 1,978,164 B | `b05ff6897c0c7bbfc1b9f5c36e73d413cc3e4fdb2ac75e40f6e3e6ac4c5b1d37` |
| **SLPI (Sensors DSP)** | `slpi.mdt` + `.b00..b20` | `slpi_ext/qcslpi8250.mbn` | `0x88000000..0x8af00000` (47 MiB) | 7,371,364 B | `98d3a56fe86f892d6a0da18a034df590a429fb028633c2612e32287afd189eca` |
| **NPU (Neural Proc)** | `npu.mdt` + `.b00..b06` | `npu_fw/qcnpu8250.mbn` | `0x86900000..0x86e00000` (5 MiB) | 1,667,312 B | `dfe880a137b53b24c6ae2de65f40c2cba1bf0a7fd3adbae4fe85b78f2bca4eba` |

> [!WARNING]
> Do **not** install Kona's unmodified `Extensions/HexagonLoader/qcpilEXT8250.inf` on `pipa`. It hardcodes Kona MTP `MemoryAddress` values (`0x96E00000..0x98900000`), which sit outside `pipa`'s UEFI PIL Reserved region (`0x86200000..0x92700000`). Leave `qcpil8250.inf` to use the ELF's own `p_paddr` carveouts inside PIL Reserved.

---

## 2. Platform Prerequisites (PEP & ACPI)

### ACPI Requirements (`acpi/make_pipa_k.py` + `DSDT.aml` / `APIC.aml` / `PPTT.aml`)
- **All 8 CPU cores**: Verified present and enabled in `APIC.dsl` (MADT GICC UID `0..7`, MPIDR `0x000..0x700`), `PPTT.dsl` (IDs `0..7`), and `DSDT.dsl` (`CPU0..CPU7`, `_HID="ACPI0007"`, `_STA=0x0F`).
- **CDSP & FastRPC**: `DSDT.dsl` defines `CDSP` (`QCOM0523 -> QCOM2523`, `_STA=0x0F`, IRQ `0x262` / GIC SPI 578, `_DEP=[PEP0, PILC, GLNK, IPC0, RPEN, SSDD, ARPC]`), `ARPC` (`QCOM2560`), `ARPD` (`QCOM258A`), `SPSS` (`QCOM2599`), and `SCSS` (`QCOM2521`). Venus is hosted under `GPU0` (`QCOM253A`).
- **`PILC` (`QCOM251B`) `_SUB` alias**: Upstream `pipa` `DSDT.dsl` defines `Device (PILC)` with only `_HID = "QCOM051B"` and omits `Alias (\_SB.PSUB, _SUB)`. Ensure `make_pipa_k.py` adds `Alias (\_SB.PSUB, _SUB)` to `PILC` so `qcsubsys_ext_cdsp8250.inf`'s `[PIL_Device_Ext]` (`MemoryReservation=0x1400000`, `MemoryAlignment=0x100000`) binds to `ACPI\VEN_QCOM&DEV_251B&SUBSYS_MTP08250`.

### PEP Requirements (`drivers/qualcommpep/` / `qcpep8250`)
- **EPSS 3-Cluster CPU DVFS** (`EnableCpuDvfs=1`): Domain 0 (`0x18591000`, Silver `cpu0–3`, 1.80 GHz), Domain 1 (`0x18592000`, Gold `cpu4–6`, 2.42 GHz), Domain 2 (`0x18593000`, Prime `cpu7`, **3.1872 GHz** SM8250-AC OPP).
- **AOP QMP Mailbox** (`EnableQmpLoadState=1`, `0x0C300000`): Required by CDSP (`0x08300000`) and ADSP/SLPI for subsystem load-state notifications alongside `RPMHPD_CX`.
- **VIDEOCC (`0x0ABF0000`, `videocc-sm8250.c`)**: Venus requires `gcc_video_ahb_clk` (`0xB004`), `gcc_video_axi0_clk` (`0xB024`), `gcc_video_axi1_clk` (`0xB028`), `gcc_video_xo_clk` (`0xB03C`), `RPMHPD_MMCX`/`MX`, Lucid PLLs `video_pll0` (`0x42C`) & `video_pll1` (`0x7D0`), RCGs `video_cc_mvs0_clk_src` (`0xB94`) & `video_cc_mvs1_clk_src` (`0xBB4`), branches `video_cc_mvs0c_clk` (`0xC34`), `video_cc_mvs0_clk` (`0xD34`), `video_cc_mvs1c_clk` (`0xCD4`), `video_cc_mvs1_div2_clk` (`0xDF4`), GDSCs `mvs0c_gdsc` (`0xBF8`), `mvs0_gdsc` (`0xD18`), `mvs1c_gdsc` (`0xC98`), `mvs1_gdsc` (`0xD98`), and ICB votes `ICBID_MASTER_VIDEO_P0 -> ICBID_SLAVE_EBI1` and `ICBID_MASTER_APPSS_PROC -> ICBID_SLAVE_VENUS_CFG`.

---

## 3. Step-by-Step Staging & Deployment

### Step 1 — Prepare Firmware & Driver Staging Tree (Linux or Windows Python 3)
Run `scripts/prepare_pipa_cdsp_video_driver.py` from the workspace:

```bash
python3 /run/media/eslam/linux/woa/woa-pipa/scripts/prepare_pipa_cdsp_video_driver.py \
  --woa-root /run/media/eslam/linux/woa
```

What this does (without copying any proprietary files into git):
1. Streams `images/NON-HLOS.bin` from `pipa_global_images_*.tgz` (or uses `--non-hlos <path>` / existing `pipa_firmware/{cdsp,video}/`) and extracts split firmware for CDSP, Venus, SLPI, NPU, and SPSS.
2. Backs up original Qualcomm Kona `.mbn` and `.cat` files into `staged_drivers/kona_orig_mbn/`.
3. Squashes Xiaomi-signed `qccdsp8250.mbn` into `staged_drivers/cdsp_video_pipa/cdsp_ext/`, `qcvss8250.mbn` into `staged_drivers/cdsp_video_pipa/venus_fw/`, and optional `qcslpi8250.mbn` / `qcnpu8250.mbn`.
4. Stages all 18 unmodified Qualcomm-signed Kona BSP SoC/FastRPC/PIL/Crypto/TrEE/SMMU/Thermal/BCL drivers into `staged_drivers/cdsp_video_pipa/soc_drivers/`.
5. Generates `resign_cdsp_video_win.ps1`, `pipa_pil_soc_safe.reg`, and `manifest.json`.

### Step 2 — Re-Sign Modified Extension Catalogs on Windows (WDK)
Because `qccdsp8250.mbn` (and optionally `qcslpi8250.mbn` / `qcvss8250.mbn`) replaces the original Qualcomm binary, regenerate and test-sign the `.cat` file on a Windows PC with WDK installed:

```powershell
# Re-sign CDSP (and optional SLPI) extension catalogs:
.\staged_drivers\cdsp_video_pipa\resign_cdsp_video_win.ps1 -CertPfx path\to\pipa_test_cert.pfx

# Also sync squashed Venus qcvss8250.mbn into qcdx8250_pipa and re-sign qcdx8250.cat:
.\staged_drivers\cdsp_video_pipa\resign_cdsp_video_win.ps1 -CertPfx path\to\pipa_test_cert.pfx -SyncVenusToQcdx
```

### Step 3 — Offline Staging via UEFI Mass Storage (Host Windows PC)
1. Boot the Xiaomi Pad 6 into **UEFI Mass Storage mode** (hold Volume Down at the Silicium splash screen). Never initialize the disk in Windows Disk Management.
2. Run **`scripts\windows\RUN_PHASE16_SOC_AI_VIDEO.bat`** (elevates automatically and runs `phase16_soc_ai_video.ps1 -Mode StageAll`):
   - Takes a full `System32\config` registry snapshot before making changes.
   - Imports `pipa_test_cert.cer` into offline `ROOT` / `AuthRoot` / `TrustedPublisher`.
   - Stages all Kona SoC drivers (`qcsubsys8250`, `qcadsprpc8250` + `libcdsprpc.dll`, `qcadsprpcd8250`, `qcpil8250`, `QcTrEE8250`, `qcscm8250`, `qcsmmu8250`, `qciommu8250`, `qcsyscache8250`, `qckmbam8250`, `qcglink8250`, `QcTftpKmdf`, `qcrpen8250`, `qcpdsr`, `qcconnectionsecurity8250`, `qcadc8250`, `qcfgbcl8250`), re-signed `qcsubsys_ext_cdsp8250.inf`, and `qcpep8250.inf` (if CI artifact is present).
   - Applies safe offline `SYSTEM` registry settings (`EnableCpuDvfs=1`, `EnableQmpLoadState=1`, `CdspRestartEnabled=0`, `SpssRestartEnabled=0`).
   - Installs `C:\woa_pipa_check\verify_soc_ai_video.ps1` + `.cmd` and registers it to run on boot.

Optional flags for `RUN_PHASE16_SOC_AI_VIDEO.bat`:
- `-Mode CdspOnly` or `-Mode SocOnly`: stage only one layer.
- `-SyncVenusToGpu`: also stage `staged_drivers\qcdx8250_pipa\qcdx8250.inf` with the synced Xiaomi `qcvss8250.mbn`.
- `-IncludeSlpi`: also stage re-signed `slpi_ext\qcsubsys_ext_scss8250.inf`.
- `-IncludeSpss`: also stage `SecurityProcessor\qcsp8250.inf` (disabled by default; enable only if Xiaomi-signed SPSS blobs are matched).
- `-Mode Dump`: collect `C:\woa_pipa_check\soc_ai_video_report.txt` and offline registry telemetry in Mass Storage mode.

---

## 4. On-Device Verification in Windows 11 ARM64

After booting Windows on the tablet (`fastboot boot <uefi.img>`, never `flash`):

1. Check the auto-generated report at `C:\woa_pipa_check\soc_ai_video_report.txt`, or run interactively on the tablet:
   ```cmd
   RUN_PHASE16_SOC_AI_VIDEO.bat -Mode VerifyOnline
   ```
2. **Expected PASS criteria**:
   - **CPU**: `Logical=8`, `PnP OK=8/8`, Task Manager shows 8 logical processors scaling across Silver / Gold / Prime (up to ~3.19 GHz).
   - **Hexagon 698 CDSP / AI**: `ACPI\QCOM2523` (`qcsubsys`), `ACPI\QCOM2560` (`qcadsprpc`), `ACPI\QCOM258A` (`qcadsprpcd`), and `ACPI\QCOM251B` (`qcPILC`) all report `Status=OK`, with `qccdsp8250.mbn`, `libcdsprpc.dll`, and `fastrpc_shell_3` present in DriverStore.
   - **Venus Video**: `ACPI\QCOM253A` (`qcdxkm8250`) reports `Status=OK`, `qcvss8250.mbn` + 9 `qcvidenc*8250.dll` MFTs are in DriverStore, and Hardware Video Decode/Encode MFTs are registered (verify 4K H.264/HEVC/VP9 playback in Movies & TV / Edge with `Video Decode` activity in Task Manager GPU tab).
   - **SoC Blocks**: `QCOM2519` (PEP), `QCOM250C` (SCM), `QCOM2532` (TrEE/Crypto), `QCOM2557` (SMMU), `QCOM251A` (GLINK), and `QCOM2524` (RPEN) all report `Status=OK`.

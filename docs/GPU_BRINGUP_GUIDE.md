# Adreno 650 GPU & Display Bring-up Guide on Xiaomi Pad 6 (`pipa`) — Phases 3, 4 & 5

This step-by-step guide explains how to prepare, stage, and verify the full graphics stack (**Adreno 650 / Display MDSS / Venus**) on the **Xiaomi Pad 6 (`pipa` — SM8250-AC)** safely using **`fastboot boot`** without permanently flashing test UEFI images over stock boot.

---

## 0. Mandatory Safety Rules Before Starting

1. **Never `fastboot flash` a test UEFI image** before full verification — always use:
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
   That way a simple reboot restores the prior boot image if any driver fails or hangs.
2. **When entering UEFI Mass Storage mode** (hold **Vol Down** at the Silicium boot screen, or boot `Mu-pipa-automsc.img`):
   - If Windows shows a popup asking to **Initialize Disk** or format/repair a drive, **click Cancel immediately**.
3. **Automatic Backup & Recovery**:
   - `phase11_gpu_stack.ps1` performs the same 4K GPT disk/partition validation checks as `phase5_drivers.ps1` and snapshots the full `Windows\System32\config` hive directory before making edits, saving its path in `LAST_CONFIG_SNAPSHOT.txt`.
   - If boot fails after driver changes, enter UEFI Mass Storage mode and run:
     ```bat
     scripts\windows\RUN_PHASE5_UNDO2.bat
     ```
4. **Never commit proprietary binaries** (`.sys`, `.mbn`, `.bin`, `.cat`, `.pfx`, or Kona `.inf` files) inside `woa-pipa/`. Keep all staged binaries outside the repository under `staged_drivers/`.

---

## 1. Downloading GitHub Actions CI Artifacts

After pushing or running the CI workflows, download the latest artifacts from successful runs:

1. **`pipa-uefi-images`** (from [`.github/workflows/build-uefi.yml`](../.github/workflows/build-uefi.yml)):
   - Contains `Mu-pipa-qpep8250.img`, `Mu-pipa-pcie-dbg.img`, `Mu-pipa-automsc.img`, and `pipa_k-DSDT.aml`.
   - Built with `--pipa-gpu` in [`acpi/make_pipa_k.py`](../acpi/make_pipa_k.py) to patch `GPU0._CRS` physical bases (`0x03D00000` / `0x03D60000` / `0x03D90000` / `0x0B290000` / `0x0B490000`) and protect touch pins `GPIO 8..11` / `GPIO 36` from PEP `TLMMGPIO` toggling (remapping to `GPIO 66` `sde_te`).
2. **`pipa-drivers-arm64`** (from [`.github/workflows/qcpep8250-arm64.yml`](../.github/workflows/qcpep8250-arm64.yml)):
   - Contains the CI-built, test-signed ARM64 driver packages:
     * `qcpep8250/` (`qcpep.sys`, `qcpep8250.inf`, `qcpep.cat`) — includes SM8250 Adreno KMD bandwidth route BCMs (`ACV`, `MC0`, `SH0`, `CN0` in `bus.c`), internal IOCTL routing (`EvtIoInternalDeviceControl`), `IOCTL_PEP_VENDOR_88882098` `{1, 0}` response, `GPU0` F-state `FOOTSWITCH`/`CLOCK` bypass gated on `GpuDisplayKeepOn` (`1` = keep GPU/MDSS transitions blocked during adapter start; `0` = let PEP manage `GPU0` normally in Stage 5b), `VerboseTrace` (`REG_DWORD` default `0` gating verbose `KDACT` `ICB>`/`CLK>`/`TLMM>` `DbgPrintEx` output), and opt-in `EnableQmpLoadState` (`REG_DWORD` default `0`; `1` maps AOP MSG RAM `0x0C300000` read-only on D0 revalidate to log QMP header state).
     * `ktz8866/` (`ktz8866.sys`, `ktz8866.inf`, `ktz8866.cat`)
     * `nt36532spi/`, `pipapwr/`, `pipabt/`, `pipausbc/`, `pipabatt/`, `pipafg/`, `pipaamp/`
     * `pipagpu/` (`pipagpu.sys`, standalone signed boot-start WDM helper in [`drivers/pipagpu/pipagpu.c`](../drivers/pipagpu/pipagpu.c)): powers Adreno CX domain, CX branch clocks, 200 MHz GMU clock, sets `FAL10` veto + `GMU_GENERAL_7=1`, optionally powers GX GDSC + `mx.lvl`/`gfx.lvl` via runtime `ForceGxOn` (default `0`), runs SCM `PAS_INIT_IMAGE`/`PAS_MEM_SETUP` to stage `a650_zap.{mdt,b00..b02}` from `System32\drivers\`, persists telemetry under `Services\pipagpu\Status`, and exposes `\Device\PipaGpu`.
     * Test signing certificates `pipa_test_cert.cer` and `pipa_test_cert.pfx` (default PFX password: `pipa`).

Download via the GitHub web UI or GitHub CLI:

```bash
# Example download via gh CLI into artifacts/ under your workspace
gh run download --name pipa-uefi-images --dir artifacts/pipa-uefi-images
gh run download --name pipa-drivers-arm64 --dir artifacts/pipa-drivers-arm64
```

> **Note:** On the Windows host running deployment scripts, place `pipa-drivers-arm64` under `artifacts\pipa-drivers-arm64\` (or `ci_artifacts\pipa-drivers-arm64\`, or pass its location via `-ArtifactsDir`).

---

## 2. Preparing the GPU Package & Dependencies Locally (`prepare_pipa_gpu_driver.py`)

On Linux (where `pipa_firmware/` and `kona_bsp/` live alongside `woa-pipa/`):

```bash
cd /run/media/eslam/linux/woa/woa-pipa
python3 -B scripts/prepare_pipa_gpu_driver.py \
  --woa-root /run/media/eslam/linux/woa \
  --fw-dir pipa_firmware \
  --kona-root kona_bsp \
  --out-dir staged_drivers
```

What [`scripts/prepare_pipa_gpu_driver.py`](../scripts/prepare_pipa_gpu_driver.py) does:
1. Squashes Xiaomi signed firmware segments using [`scripts/pil_squash.py`](../scripts/pil_squash.py) and verifies ELF integrity (`validate_elf`):
   - `pipa_firmware/gpu/a650_zap.mdt` (+ `.b00..b02`) -> `staged_drivers/qcdx8250_pipa/qcdxkmsuc8250.mbn`, checking **SHA-256** against `a650_zap.elf`.
   - `pipa_firmware/video/venus.mdt` (+ `.b00..b19`) -> `staged_drivers/qcdx8250_pipa/qcvss8250.mbn`.
2. Copies the graphics driver from `kona_bsp/Drivers/Graphics/DXKM` into `staged_drivers/qcdx8250_pipa/`, backing up the original `.mbn` files in `staged_drivers/kona_orig_mbn/`.
3. Generates inside `staged_drivers/qcdx8250_pipa/` only:
   - `pipa_panel_gop_handoff.reg`: Xiaomi Pad 6 panel geometry/refresh settings (`1800x2880` Dual-DSI 4-lane DSC 1.1, `60/120/144 Hz` DFPS, `MPORotationSupported=1`, `EnableIndependentFlip=1`, `DisableVideo=0`, `allowDrmAbove1080p=1`, `Miniport\BACKLIGHT\BacklightType=0` for external KTZ8866 I2C backlight, `DisableExternal=1` for Stage 5a — switch to `0` when testing USB-C DP Alt-Mode) and `GpuDisplayKeepOn=1`.
   - `resign_qcdx8250_win.ps1`: Windows script to regenerate `qcdx8250.cat` with `Inf2Cat.exe` and test-sign it via `signtool.exe` using `pipa_test_cert.pfx` (**mandatory** because replacing `.mbn` firmware invalidates the original catalog hash).
4. Copies the 8 `_DEP` dependency driver folders plus the `Graphics/QDCM` SoftwareComponent (`SWC\VEN_QCOM&DEV_253A&SWC_QDCM8250`, referenced by `qcdx8250.inf`) from `kona_bsp/Drivers/` into `staged_drivers/gpu_deps_pipa/`:
   - `SOC/TrEE`, `SOC/System/CacheController`, `SOC/HexagonLoader`, `SOC/SMMU`, `SOC/IOMMU`, `SOC/ResetPower/ResetProtectionEnabler`, `SOC/System/SCM`, `Subsystems/CombinedSubsystem`, `Graphics/QDCM`.
5. Verifies core D3D11/D3D12/Vulkan/OpenCL UMDs (`qcdx11arm64xum8250.dll`, `qcdx12arm64xum8250.dll`, `qcvk_icd_arm64x.json`, `qcvkarm64xum.dll`, `OpenCL_adreno.dll`) and Venus hardware video encode MFTs (`qcvidencarm64xmfth2648250.dll`, `qcvidencarm64xmfthevc8250.dll`, `qcvidencarm64xum8250.dll`) alongside `qcvss8250.mbn` ELF/SHA-256 integrity.
6. Copies `pipa_firmware/gpu/a650_zap.{mdt,b00,b01,b02}` into `staged_drivers/gpu_zap_fw/` so both Windows (`phase11_gpu_stack.ps1`) and Linux (`stage_drivers_offline.py`) stagers can stage Zap segments for `pipagpu.sys` automatically.

Transfer or share `staged_drivers/qcdx8250_pipa/`, `staged_drivers/gpu_deps_pipa/`, and `staged_drivers/gpu_zap_fw/` to the Windows host used for tablet deployment.

### Re-signing `qcdx8250.cat` on Windows (Before Phase 5)

If Windows SDK + WDK are installed on your Windows host, run manually (or let `RUN_PHASE11_STAGE4_GPU.bat` invoke it automatically):

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "..\staged_drivers\qcdx8250_pipa\resign_qcdx8250_win.ps1" `
  -CertPfx "..\artifacts\pipa-drivers-arm64\pipa_test_cert.pfx"
```

---

## 3. Stage 3: Injecting & Testing `_DEP` Dependencies + `qcpep8250` + `ktz8866` + Boot-Start `pipagpu`

Verify the dependency stack and `pipagpu` CX/SMMU/Zap staging first **without** the full GPU driver to rule out early BSODs (`0x14B` / `0x14E`) or system hangs:

1. Put the tablet into **UEFI Mass Storage** mode (`Vol Down` at the Silicium screen or `Mu-pipa-automsc.img`).
2. **Option A — Windows Host (`phase11_gpu_stack.ps1 -Stage Deps`):**
   Run as Administrator:
   ```bat
   scripts\windows\RUN_PHASE11_STAGE3_DEPS.bat
   ```
   Optional flags:
   - `-NoPipaGpu` — skip staging `pipagpu.sys`, `a650_zap.{mdt,b00..b02}`, and `Services\pipagpu`.
   - `-ForceGxOn 1` — enable runtime GX GDSC + `mx.lvl`/`gfx.lvl` RPMh voting inside `pipagpu.sys` (default `0`, keeping GX collapsed for GMU/GPU RSC).
   - `-DisplayKeepOn 0|1` — set `GpuDisplayKeepOn` (default `1`).

   **Option B — Linux Host (`stage_drivers_offline.py --gpu-stage deps`):**
   ```bash
   sudo python3 -B scripts/linux/stage_drivers_offline.py \
     --win-root /mnt/pipa_win \
     --artifacts-dir /path/to/artifacts/pipa-drivers-arm64 \
     --staged-dir /path/to/staged_drivers \
     --kona-drivers /path/to/kona_bsp/Drivers \
     --firmware-dir /path/to/pipa_firmware \
     --gpu-stage deps \
     --apply-offline-reg \
     --apply
   ```
   Pass `--no-pipagpu` to omit `pipagpu`, or `--force-gx-on 1` to set `ForceGxOn=1` (default `0`).

   In **both** Stage 3 (`Deps`) and Stage 5 (`Gpu`), the deployment scripts automatically:
   - Take a full snapshot of `System32\config` (`LAST_CONFIG_SNAPSHOT.txt` on Windows, `pipa-offline-backup-*` on Linux).
   - Import `pipa_test_cert.cer` into offline `ROOT`, `AuthRoot`, and `TrustedPublisher` stores (`SOFTWARE` hive) so test-signed drivers including `Start=0` `pipagpu.sys` load at boot.
   - Inject [`scripts/windows/batch_gpu_deps.txt`](../scripts/windows/batch_gpu_deps.txt) `_DEP` drivers, CI-signed `qcpep8250`, and `ktz8866`.
   - Stage `pipagpu.sys` + `a650_zap.{mdt,b00,b01,b02}` into `Windows\System32\drivers\` and register `HKLM\SYSTEM\ControlSet001\Services\pipagpu` with `Type=1`, **`Start=0` (boot-start)**, `ErrorControl=1`, `ImagePath=\SystemRoot\System32\drivers\pipagpu.sys` (`REG_EXPAND_SZ`), and `ForceGxOn=0` (unless `--no-pipagpu` / `-NoPipaGpu` is passed).
   - Install the upgraded `C:\pipa-logs\dump_gpu.cmd` and register `Run\PipaGpuLogs`.
   - Configure `CrashControl` (`AutoReboot=0`), `GpuDisplayKeepOn=1`, and `ConfigFlags=0x20` on `QCOM2576`, `QCOM258C`, `QCOM251B`, `QCOM2509`, `QCOM259B`, `QCOM2519`, and `PIPA8866`.

3. Exit Mass Storage (`Vol Up`), enter fastboot, and test boot the UEFI image:
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
4. Verify:
   - Windows reaches the desktop cleanly without bugchecks.
   - `C:\pipa-logs\gpu-pipagpu-sc.txt` shows `pipagpu` `RUNNING` (`Start=0`) and `C:\pipa-logs\gpu-pipagpu-reg.txt` shows `Services\pipagpu\Status` telemetry populated (`CxGdscrAfter`, `SmmuIdr0`, `MdssHwVersion`, `MdpHwVersion`, `ScmPasSupported=1`, `ZapMdtStatus=0`, `ZapInitStatus=0`, `ZapMemSetupStatus=0`, `ZapSegmentsLoaded >= 1`).
   - UEFI GOP display, touch (`nt36532spi`), Bluetooth (`pipapwr`), and backlight (`ktz8866`) keep working.

---

## 4. Enabling KDNET & Connecting WinDbg (`pipa_gpu_watch.txt`)

To monitor `pipagpu.sys` and GPU/DEP driver loading and inspect GPUCC/DISPCC/SMMU registers live:

1. Enter **UEFI Mass Storage** and run:
   ```bat
   scripts\windows\RUN_PHASE9_KD_ON.bat
   ```
   (Disable later with `scripts\windows\RUN_PHASE9_KD_OFF.bat`).
2. On the Windows host, open **WinDbg**:
   - **File -> Attach to kernel -> Net**
   - Port: `50000` | Key: `1.2.3.4` | Enable **Break on connection**.
3. Boot the tablet via:
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
4. At initial breakpoint (`brk`) in WinDbg, execute:
   ```text
   $$< C:\path\to\woa-pipa\debug\windbg\pipa_gpu_watch.txt
   ```
   The script automatically:
   - Enables `IHVDRIVER` output: `ed nt!Kd_IHVDRIVER_Mask 0xf`
   - Places module-load breakpoints on boot-start `pipagpu.sys` plus `qcpep.sys`, `QcTrEE8250.sys`, `qcsyscache8250.sys`, `qcpil8250.sys`, `qciommu8250.sys`, `qcsmmu8250.sys`, `qcsubsys8250.sys`, `ktz8866.sys`, and `qcdxkm8250.sys`.
   - Lists loaded modules (`lm m pipagpu`, `lm m qc*`, `lm m ktz*`, `lm m dxg*`).
   - Provides PnP, `Services\pipagpu\Status`, and physical MMIO inspection helpers:
     ```text
     !devnode 0 1 ACPI\QCOM253A
     !reg querykey \Registry\Machine\System\CurrentControlSet\Services\pipagpu\Status
     pipagpustat
     !dd [uc] 0x3d90000 L20   $$ GPUCC (gx_gdsc=+0x100c, cx_gdsc=+0x106c, cx_gmu=+0x1098, cxo=+0x109c)
     !dd [uc] 0xaf00000 L20   $$ DISPCC (mdp=+0x200c, mdss_core_gdsc=+0x3000)
     !dd [uc] 0x3da0000 L20   $$ KGSL SMMU (MMU1; never read 0x03DA6000)
     ```

---

## 5. Stage 5a: Enabling 3D GPU / GMU with `GpuDisplayKeepOn=1`

After Stage 3 passes and KDNET is connected (keep KDNET active for first GPU boot):

1. Put the tablet into **UEFI Mass Storage**.
2. **Option A — Windows Host (`phase11_gpu_stack.ps1 -Stage Gpu`):**
   ```bat
   scripts\windows\RUN_PHASE11_STAGE4_GPU.bat
   ```
   (Equivalent to `phase11_gpu_stack.ps1 -Stage Gpu -DisplayKeepOn 1 -ForceGxOn 0`; pass `-NoPipaGpu` or `-ForceGxOn 1` if overriding defaults.)

   **Option B — Linux Host (`stage_drivers_offline.py --gpu-stage gpu`):**
   ```bash
   sudo python3 -B scripts/linux/stage_drivers_offline.py \
     --win-root /mnt/pipa_win \
     --artifacts-dir /path/to/artifacts/pipa-drivers-arm64 \
     --staged-dir /path/to/staged_drivers \
     --kona-drivers /path/to/kona_bsp/Drivers \
     --firmware-dir /path/to/pipa_firmware \
     --gpu-stage gpu \
     --force-gx-on 0 \
     --apply-offline-reg \
     --apply
   ```
   What Stage 5 (`Gpu`) performs automatically:
   - Verifies `qcdx8250.cat` is re-signed (or runs `resign_qcdx8250_win.ps1` automatically on Windows if WDK is present).
   - Imports `pipa_test_cert.cer` into `ROOT`, `AuthRoot`, and `TrustedPublisher`.
   - Stages/refreshes `pipagpu.sys` + `a650_zap.{mdt,b00,b01,b02}` into `Windows\System32\drivers\` and registers `Services\pipagpu` (`Start=0`, `ForceGxOn=0|1`) unless `-NoPipaGpu` / `--no-pipagpu` is set.
   - Applies `pipa_panel_gop_handoff.reg` with `GpuDisplayKeepOn=1` (prevents `disp_cc_mdss_*` clocks and `mdss_core_gdsc` from collapsing during early D3/F-state transitions).
   - Sets `ConfigFlags=0x20` on `QCOM253A` (`\_SB.GPU0`).
   - Installs the upgraded `C:\pipa-logs\dump_gpu.cmd` under `Run\PipaGpuLogs`.
   - Injects `staged_drivers\qcdx8250_pipa\qcdx8250.inf` via `DISM` (or stages `30_qcdx8250_pipa` into `unattend.xml` on Linux).

3. Exit Mass Storage and boot:
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
4. Watch WinDbg and verify after logon using the upgraded `C:\pipa-logs\dump_gpu.cmd` outputs:
   - No black screen and no Code 43 / Code 10 in **Device Manager** (`Display adapters`).
   - Logs inside `C:\pipa-logs\`:
     * `gpu-last-run.txt` (timestamp banner)
     * `gpu-pipagpu-reg.txt` (`Services\pipagpu` + `Status` subkey)
     * `gpu-pipagpu-sc.txt` (`sc query pipagpu`)
     * `gpu-pep-reg.txt` (`Services\qcpep_8480\Parameters` and `Services\QCDX`)
     * `gpu-display-devices.txt` (`pnputil /enum-devices /class Display /drivers`)
     * `gpu-problem-devices.txt` (`pnputil /enum-devices /problem`)
     * `gpu-all-devices.txt` (`pnputil /enum-devices /drivers`)
     * `gpu-events.txt` & `gpu-dxgkrnl-events.txt` (`Display`, `DXGKrnl`, and `Kernel-PnP` System event log entries)
     * `dxdiag.txt` (verify Adreno adapter is active with Direct3D / OpenCL / Vulkan).

### 5.1 `Services\pipagpu\Status` Telemetry & `\Device\PipaGpu` IOCTLs

[`drivers/pipagpu/pipagpu.c`](../drivers/pipagpu/pipagpu.c) persists non-fatal `REG_DWORD` telemetry under `HKLM\SYSTEM\CurrentControlSet\Services\pipagpu\Status` and mirrors it in `PIPAGPU_STATUS` (`104` bytes, `Magic = 0x55504750` `'PGPU'`, defined in [`drivers/pipagpu/pipagpu_ioctl.h`](../drivers/pipagpu/pipagpu_ioctl.h)):

| Phase / Source | `Services\pipagpu\Status` Keys (`REG_DWORD`) | Meaning |
|---|---|---|
| **`DriverEntry`** (boot hardware init) | `CxGdscrBefore`, `CxGdscrAfter`, `CxHwCtrl`, `GmuClkRcgCmd`, `GmuClkCxCbcr`, `SmmuScr0`, `SmmuIdr0`, `MdssHwVersion`, `MdpHwVersion`, `DispGdscr`, `DispMdpCbcr`, `GxGdscr`, `ForceGxOn`, `FalIntf`, `FalNextIntf`, `GmuGeneral7` | Captures CX GDSC bring-up, 200 MHz GMU clock state, GPU SMMU `sCR0`/`IDR0`, MDSS/MDP hardware version registers (`0x0AE00000`/`0x0AE01000`), read-only DISPCC snapshot (`DispGdscr` `0x0AF03000`, `DispMdpCbcr` `0x0AF0200C`), runtime `ForceGxOn` flag (`0x03D00000` probed only when `ForceGxOn != 0 && (GxGdscr & 0x80000000) != 0`), `FAL10` veto registers, and `GMU_GENERAL_7=1`. |
| **`ZapProbeThread`** (async boot volume poll + SCM PIL) | `ScmPasSupported`, `VenusPasSupported`, `ZapMdtStatus`, `ZapMdtSize`, `ZapInitStatus`, `ZapMemSetupStatus`, `ZapSegmentsLoaded` | Confirms `pas_is_supported(13)` (Adreno GPU Zap) and `pas_is_supported(9)` (Venus video decode/encode), `a650_zap.mdt` read status and byte size (`ZapMdtSize`), `PAS_INIT_IMAGE(13)`, `PAS_MEM_SETUP(13)`, and loaded segment count (`0xFFFFFFFF` = `PIPAGPU_STATUS_NOT_RUN` while pending). |
| **`IOCTL_PIPAGPU_AUTH_ZAP`** (on-demand auth probe) | `ZapAuthStatus`, `ZapAuthRes`, `ZapRemoteStateStatus`, `ZapRemoteStateRes` | Records SCM `x0`/`x1` from `PAS_AUTH_AND_RESET(13)` (`SCM_SVC_PIL` `0x02`, cmd `0x05`) and `SET_REMOTE_STATE(0, 13)` (`SCM_SVC_BOOT` `0x01`, cmd `0x0A`). |

`pipagpu.sys` also exposes a failure-tolerant WDM device interface `\Device\PipaGpu` (`\DosDevices\PipaGpu` -> `\\.\PipaGpu`; if device creation fails, `DriverEntry` still returns `STATUS_SUCCESS`):
- **`IOCTL_PIPAGPU_GET_STATUS`** (`CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)`): at `PASSIVE_LEVEL`, performs live MMIO readback of `GPU_CC_CX_GDSCR` (`0x03D9106C` -> `CxGdscrAfter`), `GPU_CC_GX_GDSCR` (`0x03D9100C` -> `GxGdscr`), and `GPU_CC_CX_HW_CTRL` (`0x03D91540` -> `CxHwCtrl`), plus `FAL_INTF` (`0x03D7E3C0`), `FALNEXT_INTF` (`0x03D7E3C4`), and `GMU_GENERAL_7` (`0x03D7E730`) when CX power bit `0x80000000` is active (never reading `0x03D00000`), updates `g_Status` and `Services\pipagpu\Status`, and returns `PIPAGPU_STATUS`.
- **`IOCTL_PIPAGPU_AUTH_ZAP`** (`CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)`): executes `PAS_AUTH_AND_RESET(13)` + `SET_REMOTE_STATE(0, 13)`, updates `Services\pipagpu\Status`, and returns `PIPAGPU_AUTH_ZAP_RESULT`.

---

## 6. Stage 5b: Testing `GpuDisplayKeepOn=0`, 120Hz/144Hz Refresh Rates & Display Power Off (`ktz8866`)

Once Stage 5a display output is stable:

1. **Disable the display clock keep-on lock (`GpuDisplayKeepOn=0`)**:
   - Enter **UEFI Mass Storage** and run:
     ```bat
     scripts\windows\RUN_PHASE11_STAGE4_GPU.bat -DisplayKeepOn 0
     ```
   - Boot with `fastboot boot Mu-pipa-qpep8250.img` and confirm `qcpep` manages `mdss_core_gdsc`, `disp_cc_mdss_*`, and `GPU0` F-state `FOOTSWITCH`/`CLOCK` transitions cleanly (since `GpuDisplayKeepOn=0` disables both the display clock lock and the `GPU0` bypass in `hw_backend_core.c`) without black screens or hangs.
2. **Test Refresh Rates (`60 / 120 / 144 Hz`)**:
   - Open Windows **Settings -> System -> Display -> Advanced display**.
   - Switch between `60 Hz`, `120 Hz`, and `144 Hz` and check for image stability without flicker or corruption (DSC Dual-DSI).
3. **Test Display Sleep, Backlight (`ktz8866`), Touch (`nt36532spi`) & BT (`pipapwr`) Suspend/Resume**:
   - Press the power button to turn off the display (or wait for Windows display timeout):
     * `ktz8866.sys` handles both `GUID_CONSOLE_DISPLAY_STATE` (`0` = `PowerMonitorOff`, `1` = `PowerMonitorOn`, `2` = `PowerMonitorDim`) and `KtzD0Exit` (zeroing `0x04`/`0x05` and clearing `BL_EN` bit 6 in `0x08` without touching `KTZ_BIAS_CFG1` `0x09`), using a `500 ms` SPB I2C timeout (`KTZ_SPB_TIMEOUT_MS`), perceptual quadratic gamma mapping (`GammaCurve=1` default in device HW key; `0` = linear), and smooth ramp (`RampStepMs=512` ms default in `KTZ_BL_CFG2` `0x03`; telemetry `KtzBlCfg2`, `KtzGammaCurve`).
     * `nt36532spi.sys` handles `GUID_CONSOLE_DISPLAY_STATE` (emitting `tip=0` lift reports and pausing polling on `PowerMonitorOff`, scheduling `NtBringUpWorkItem` FW verification on `PowerMonitorOn`/`Dim`), computes real elapsed HID scan time via `KeQueryInterruptTime()`, and supports optional touch GPIO `WdfInterruptCreate` alongside timer polling.
     * `pipapwr.sys` runs `PwrD0Exit` (QCA IBS sleep byte `0xFE` when `KeepControllerAwake=0`) and `PwrD0Entry` BT resume recovery without duplicating child PDOs (honoring `BdAddrLo`/`BdAddrHi`; `pipabt` keeps `EnableLegacyBtProbe=0` by default).
   - Brightness can be controlled with zero dependencies via [`tools/pipa-brightness/`](../tools/pipa-brightness/) (`pipa-brightness.exe` native ARM64 tray/CLI app or `pipa-brightness.ps1` PowerShell fallback) over `\\.\PipaBacklight` (`IOCTL_KTZ8866_GET_BRIGHTNESS` `0x800`, `SET_BRIGHTNESS` `0x801`, `RELOAD_REGISTRY` `0x802`, `GET_CONFIG` `0x803`, `SET_CONFIG` `0x804`), with smooth 0–100% slider, `Win+Alt+Up/Down/0` hotkeys, live gamma/ramp tuning, and reboot persistence (`FLG_ADDREG_NOCLOBBER` in `ktz8866.inx` + `HKCU\Software\woa-pipa\PipaBrightness`). Check that `NT36532` touch keeps stable panel bias (`LCM_POS`/`LCM_NEG`) across backlight-off transitions.
4. **Verify Hardware Video Decode/Encode (Venus `qcvss8250.mbn` + `qcvidenc*` MFTs)**:
   - Confirm `Services\pipagpu\Status\VenusPasSupported=1` (TrustZone accepts PAS ID `9` for Venus).
   - `qcdx8250.inf` registers the ARM64X Media Foundation hardware video encoders:
     * `{7790EE16-08E3-426d-AADA-F96774308EA1}` — `QCOM Hardware Encoder - H264` (`qcvidencarm64xmfth2648250.dll`)
     * `{5AAFFE75-4EA4-424C-89E3-4A1E3F9A570D}` — `QCOM Hardware Encoder - HEVC` (`qcvidencarm64xmfthevc8250.dll`)
   - Hardware video decode (DXVA2 / D3D11 / D3D12 Video) runs via `qcdx11arm64xum8250.dll` / `qcdx12arm64xum8250.dll` + `qcvss8250.mbn` (ensure `Services\QCDX\Parameters\DisableVideo=0`).
   - When testing USB-C DisplayPort Alt-Mode external displays (see [`TYPEC_BATTERY_GUIDE.md`](TYPEC_BATTERY_GUIDE.md)), set `Services\QCDX\Parameters\DisableExternal=0`.
5. **Once verification is complete**:
   - Disable KDNET via `scripts\windows\RUN_PHASE9_KD_OFF.bat` for faster daily boot times.

---

## 7. Offline ARM64 PE Analyzer (`scripts/analyze_qcdx8250.py`)

Use [`scripts/analyze_qcdx8250.py`](../scripts/analyze_qcdx8250.py) (pure Python 3 stdlib, read-only) on Linux before modifying or patching Qualcomm graphics kernel binaries:

```bash
# Default targets: staged_drivers/qcdx8250_pipa/{qcdxkm8250.sys,qcdxkmrs38250.sys}
python3 -B scripts/analyze_qcdx8250.py

# Explicit paths, full xref output, or structured JSON
python3 -B scripts/analyze_qcdx8250.py --verbose /path/to/qcdxkm8250.sys
python3 -B scripts/analyze_qcdx8250.py --json /path/to/qcdxkm8250.sys > qcdx_analysis.json
```

What it reports:
- File size, SHA-256, PE32+ Machine (`0xAA64` / ARM64), timestamp, entry point, `ImageBase`, and section layout.
- `.rsrc` `VS_FIXEDFILEINFO` and `StringFileInfo` (`FileVersion`, `ProductVersion`, `OriginalFilename`).
- Static/delay import DLLs (highlighting `qcpil8250`, `qcsmmu8250`, `dxgkrnl`, `ntoskrnl`, `hal`, `ksecdd`, `wdfldr`).
- Exact RVAs and raw file offsets of ASCII and UTF-16LE strings (`qcdxkmsuc*.mbn`, `qcvss*.mbn`, `PIL`, `MDSS`, `MDP`, `HW_VERSION`, `DSI`, `KeepUefiBuffer`, `ForceSeamlessBootTransition`, `PanelOverride`, `DSIRefreshRate`, `GMU`, `RSCC`, `\Device\QCOM_PEPDriver`), plus AArch64 `ADRP+ADD` / `ADRP+LDR` / `ADR` cross-references mapped to `.pdata` functions.

Key verified baseline findings on Kona DXKM binaries:
- **`qcdxkm8250.sys`** (`2,912,864` bytes, `FileVersion=27.20.2140.0000`, `OriginalFilename=qcdxkm8180.sys`, 3,057 `.pdata` functions): does **not** statically import `qcpil8250`, `qcsmmu8250`, or `dxgkrnl` (communicates via `\Device\DxgKrnl`, `\Device\QCOM_PEPDriver`, and `IOCTL_PIL_TZ_*`). It has `0` hits for `qcdxkmsuc8250.mbn`—its `PAGE` firmware table at `0x00343E30..0x00343EA8` (`qcdxkmsuc{850,8150,7180,8280}.mbn`) is referenced in `PAGE` function `0x002B9068..0x002B9594` alongside `SecureUcodeLoad`/`SecureUcodeAuthenticate`.
- **`qcdxkmrs38250.sys`** (`3,126,888` bytes, `FileVersion=1.0.0260.0000`, `OriginalFilename=qcdxkm8150.sys`, 2,826 `.pdata` functions): references `qcdxkmsuc{8953,8996,8998,850,8150}.mbn` at `0x0035CC3C..0x00362208` (`PAGE`), `KeepUefiBuffer` (`0x0040E980`, xref `0x00338B7C`), `Miniport\PanelOverride` (`0x0040F9C0`), and `DisableTzMDSSRestore` (`0x0040E388`, xref `0x003014D8`).

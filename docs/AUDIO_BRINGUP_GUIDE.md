# Audio Bring-up Guide (ADSP + Quad AW88261 Amps + WCD9380) on Xiaomi Pad 6 (`pipa`) — Phase 14

This guide documents the end-to-end architecture, preparation, offline deployment, and live diagnostics for **audio on Xiaomi Pad 6 (`pipa` — SM8250-AC)** running **Windows 11 ARM64**, covering:
- **Quad smart speaker amplifiers** (`4x Awinic AW88261` over `i2c1` / `i2c3` + `TERTIARY_TDM_RX_0`),
- **Codec & microphone path** (`Qualcomm WCD9380` on `SWR1` / `SWR2` + `VA_MACRO`),
- **ADSP subsystem & PIL** (Xiaomi-signed `adsp.mbn` + Qualcomm Kona Audio BSP drivers), and
- **Quick-win audio alternatives** (Bluetooth A2DP/HFP and USB-C audio) that work independently of ADSP.

---

## 0. Mandatory Safety Rules Before Starting

1. **Always test UEFI images via `fastboot boot` first** (never `fastboot flash` before full verification):
   ```bat
   fastboot boot Mu-pipa-qpep8250.img
   ```
   Confirm the UEFI image was built with `--pipa-audio` (in addition to `--pipa-qup --pipa-i2c15 --pipa-spi4 --pipa-gpu` etc.) so `I2C1` and `I2C3` do not collide with Touch SPI (`SPI4`) and `ACPI\PIPA8826` devices are present in `DSDT`.
2. **Never install raw Kona `qcadsp8250.mbn`**:
   - Qualcomm Kona BSP's `Extensions\Subsystems\Audio\qcadsp8250.mbn` uses Kona test/MTP signing and fails Xiaomi `pipa` TrustZone PIL authentication.
   - Always generate Xiaomi-signed `staged_drivers\audio_pipa\` using [`scripts/prepare_pipa_audio_driver.py`](../scripts/prepare_pipa_audio_driver.py) and re-sign `qcsubsys_ext_adsp8250.cat` on Windows with `resign_adsp_ext_win.ps1` before injecting.
3. **Speaker Amplifier Gain & Thermal Safety**:
   - [`drivers/pipaamp/pipaamp.c`](../drivers/pipaamp/pipaamp.c) enforces a kernel-level safety attenuation floor (`MinVolAtten = 0x60` = `-12.0 dB` default, and `InitialVolAtten >= MinVolAtten`) both during ACF/fallback initialization and on every runtime `IOCTL_PIPAAMP_SET_VOLUME` request.
   - To keep all four speaker amplifiers powered down/muted while debugging ADSP/TDM clocks first, deploy with `-EnableSpeakerAmp 0` (Windows) or `--enable-speaker-amp 0` (Linux); `pipaamp.sys` rejects runtime unmute IOCTLs (`STATUS_ACCESS_DENIED`) while `EnableSpeakerAmp = 0`.
4. **Never commit proprietary binaries** (`.mbn`, `.bin`, `.so*`, `.cat`, `.sys`, `.pfx`, `.tgz`) inside `woa-pipa/`. Keep `pipa_firmware/`, `kona_bsp/`, `artifacts/`, and `staged_drivers/` strictly outside the repository.
5. **Snapshot & Rollback**:
   - `phase14_audio.ps1` backs up the full `Windows\System32\config` hive directory before modifying offline registry state (`LAST_CONFIG_SNAPSHOT.txt`). To restore after a failed test boot, enter UEFI Mass Storage mode and run `scripts\windows\RUN_PHASE5_UNDO2.bat`.

---

## 1. Verified `pipa` Audio Hardware & Driver Map

Sources: `ref_linux/sm8250-xiaomi-pipa-pipamainline.dts`, `uefi/patches/0001-pipa-fix-boot-ram-manager.patch`, and `kona_bsp` Audio INFs.

### 1.1 Quad Smart Speaker Amplifiers (`4x AW88261` -> `ACPI\PIPA8826`)

All four speakers share **`TERTIARY_TDM_RX_0`** (`TLMM_WEST` pins `GPIO 133` `mi2s2_sck`, `GPIO 134` `mi2s2_data0`, `GPIO 135` `mi2s2_ws`, `GPIO 137` `mi2s2_data1`, 8 mA drive) and are controlled over two QUP0 I2C buses at 400 kHz:

| Instance (`_UID`) | ACPI Node | I2C Bus & Physical Base | 7-Bit I2C Addr | Reset GPIO (Active High) | INT GPIO | `channel` | `rx_slot` | Tuning Payload |
|---|---|---|---|---|---|---|---|---|
| `0` | `AMP0` | `\_SB.I2C1` (`QUP0 SE1 @ 0x00984000`, GSIV `0x27A`, `GPIO 4/5`) | `0x36` | `GPIO 144` (`TLMM_WEST`) | `GPIO 129` | `0` | `1` | `C:\Windows\System32\drivers\aw882xx_acf.bin` |
| `1` | `AMP1` | `\_SB.I2C1` (`QUP0 SE1 @ 0x00984000`, GSIV `0x27A`, `GPIO 4/5`) | `0x37` | `GPIO 62` (`TLMM_SOUTH`) | — | `1` | `1` | `C:\Windows\System32\drivers\aw882xx_acf.bin` |
| `2` | `AMP2` | `\_SB.I2C3` (`QUP0 SE3 @ 0x0098C000`, GSIV `0x27C`, `GPIO 119/120`) | `0x34` | `GPIO 6` (`TLMM_NORTH`) | `GPIO 7` | `2` | `0` | `C:\Windows\System32\drivers\aw882xx_acf.bin` |
| `3` | `AMP3` | `\_SB.I2C3` (`QUP0 SE3 @ 0x0098C000`, GSIV `0x27C`, `GPIO 119/120`) | `0x35` | `GPIO 78` (`TLMM_NORTH`) | `GPIO 92` | `3` | `0` | `C:\Windows\System32\drivers\aw882xx_acf.bin` |

### 1.2 Codec (`WCD9380`), ADSP PIL (`0x8BB00000`), and Windows Driver Chain

| Layer / Node | Hardware / Memory Detail | ACPI / PnP ID | Driver Package |
|---|---|---|---|
| **ADSP Reserved RAM** | `adsp_mem @ 0x8BB00000`, size `0x02500000` (`0x8BB00000..0x8E000000`, inside UEFI `"PIL Reserved"` `0x86200000..0x92700000`); `"ADSP RPC"` at `0x92700000` (`0x00800000`) | — | UEFI `MemoryMapLib.c` + Xiaomi-signed `adsp.mbn` |
| **PIL Loader** | TZ PIL authentication (`qcpil8250.sys`) | `ACPI\QCOM251B` | `gpu_deps_pipa/SOC/HexagonLoader` (`qcpil8250.inf`) |
| **ADSP Subsystem & Extension** | Boots Xiaomi-signed `qcadsp8250.mbn` + `ADSP/*.so*` | `ACPI\QCOM251D` | `qcsubsys8250.inf` + **`staged_drivers/audio_pipa/qcsubsys_ext_adsp8250.inf`** |
| **FastRPC & Audio RPC Daemon** | ADSP <-> HLOS RPC + Audio RPC | `ACPI\QCOM2560`, `ACPI\QCOM258A` | `qcadsprpc8250.inf`, `qcadsprpcd8250.inf` |
| **Slimbus & ADCM** | Child PDO chain under ADSP (`SLM1` -> `ADCM`) | `ADSP\QCOM2510` -> `SLM1\QCOM2524` | `qcslimbus8250.inf`, `qcadcm8250.inf` |
| **Audio Device & Miniport** | `AUDD` (`MBHC` + `WCD9380` on `SWR1` `RX_CODEC_DMA_RX_0` / `SWR2` `TX_CODEC_DMA_TX_3` + `VA_MACRO` DMIC dependency; `WCD9380` reset `GPIO 32`) | `ADCM\QCOM2525`, `AUDD\QCOM2537`, `AUDD\QCOM252C` | `qcauddev8250.inf` + `qcauddev_ext8250.inf`, `qcaudminiport_Base8250.inf` + `qcaudminiportMTP_Extension8250.inf` |
| **Quad Speaker Amps** | `4x AW88261` over `I2C1` / `I2C3` | `ACPI\PIPA8826` (`_UID 0..3`) | CI `pipaamp\pipaamp.inf` (`pipaamp.sys`) |
| **Clocks & TDM Pins** | `QUP0 SE1/SE3` (`gcc_qupv3_wrap0_s1_clk`, `s3_clk`) + `GPIO 133/134/135/137` (`mi2s2`) | `ACPI\QCOM2519` (`PEP0`) | CI `qcpep8250\qcpep8250.inf` (`AudioKeepOn=1`, `TertTdmPinInit=1`) |

### 1.3 Quick-Win Audio Alternatives (Independent of ADSP)

While validating or debugging the internal ADSP/TDM speaker path, two external audio paths work independently:
1. **Bluetooth A2DP / HFP Audio**: Uses QCA6390 UART6 (`pipapwr.sys` + `pipabt.sys`, `H4` + `SCO`) once Bluetooth pairing is active — does not require `qcsubsys` ADSP or `pipaamp`.
2. **USB-C Digital & Analog Audio**:
   - **USB-C DAC / UAC1/UAC2 headsets**: Routed through `URS0` (`DWC3 @ 0x0A600000`, `QcUSBAudio8250` / inbox USB Audio class driver) when KDNET-over-USB is disabled (`RUN_PHASE9_KD_OFF.bat`).
   - **Passive USB-C analog headsets**: Routed via `FSA4480` (`ACPI\FSA04480` at `i2c15:0x42`, managed by `pipausbc.sys`).

---

## 2. Preparing Xiaomi-Signed ADSP Package (`prepare_pipa_audio_driver.py`)

Run [`scripts/prepare_pipa_audio_driver.py`](../scripts/prepare_pipa_audio_driver.py) on Linux (pure Python 3 stdlib — reads `NON-HLOS.bin` FAT16/FAT32 directly without requiring `mtools`):

```bash
cd /run/media/eslam/linux/woa/woa-pipa
python3 -B scripts/prepare_pipa_audio_driver.py \
  --woa-root /run/media/eslam/linux/woa \
  --fw-dir pipa_firmware \
  --kona-root kona_bsp \
  --out-dir staged_drivers
```

Optional overrides:
- `--rom-tgz /path/to/pipa_global_images_*.tgz` — streams `images/NON-HLOS.bin` from the stock Xiaomi fastboot `.tgz` into a temporary file, extracts ADSP blobs, and deletes the temporary `NON-HLOS.bin` automatically.
- `--non-hlos /path/to/NON-HLOS.bin` — read directly from an already-extracted `NON-HLOS.bin`.
- `--force-extract` — re-extract `pipa_firmware/adsp/` even if already populated.

What the script executes and verifies:
1. Extracts `adsp.mdt`, `adsp.b00..adsp.b18` (19 segments), and protection-domain JSONs (`adspr.jsn`, `adspua.jsn`) into `<woa-root>/pipa_firmware/adsp/`.
2. Validates `pipa_firmware/misc/aw882xx_acf.bin` (`AW_ACF_MAGIC_ID 0x0A15F908`, `CRC-8` poly `0x8C`, 32-bit chunk byte-sum, and `AW88261` `DATA_TYPE_REG` / `PROFILE_MUSIC` entries for all 4 channels `0..3`).
3. Backs up original Kona `Extensions/Subsystems/Audio/{qcadsp8250.mbn,qcsubsys_ext_adsp8250.inf,qcsubsys_ext_adsp8250.cat,ADSP/*}` into `<woa-root>/staged_drivers/kona_orig_mbn/` without touching GPU backups (`qcdxkmsuc8250.mbn`, `qcvss8250.mbn`).
4. Stages `<woa-root>/staged_drivers/audio_pipa/`:
   - Copies `kona_bsp/Extensions/Subsystems/Audio/` (`qcsubsys_ext_adsp8250.inf`, `ADSP/` 34 modules).
   - Squashes `pipa_firmware/adsp/adsp.mdt` via [`scripts/pil_squash.py`](../scripts/pil_squash.py) into `staged_drivers/audio_pipa/qcadsp8250.mbn` (`ELF32`, 20 segments, `PT_LOAD` `0x89500000..0x8BA00000`, `0x2500000` = 37 MiB span) and confirms its SHA-256 (`05345c36...`) differs from Kona's original `qcadsp8250.mbn` (`024de474...`, 26 MiB).
   - **Patches `MemoryReservation` in staged `qcsubsys_ext_adsp8250.inf`** from Kona's `0x1a00000` (26 MiB) to **`0x2500000` (37 MiB)** so `qcpil8250.sys` reserves enough PIL memory for Xiaomi `pipa`'s larger ADSP ELF.
   - Copies `pipa_firmware/misc/aw882xx_acf.bin` -> `staged_drivers/audio_pipa/aw882xx_acf.bin`.
   - Audits Kona BSP WCD9380 / `VA_MACRO` DMIC / ACDB (`qcacsp_mtp8250.inf` + `*_cal.acdb`) / PDR (`qcpdsr.inf`) readiness and writes `staged_drivers/audio_pipa/audio_staging_manifest.json`.
   - Generates `staged_drivers/audio_pipa/resign_adsp_ext_win.ps1`.

### Re-signing `qcsubsys_ext_adsp8250.cat` on Windows (Mandatory Before DISM Injection)

Because `qcadsp8250.mbn` was replaced with Xiaomi's signed ADSP ELF, `qcsubsys_ext_adsp8250.cat` must be regenerated and test-signed on Windows (run manually below, or let `phase14_audio.ps1` invoke it automatically when Windows SDK/WDK is installed):

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "..\staged_drivers\audio_pipa\resign_adsp_ext_win.ps1" `
  -CertPfx "..\artifacts\pipa-drivers-arm64\pipa_test_cert.pfx"
```

---

## 3. UEFI (`--pipa-audio`) & `pipaamp` Architecture

### 3.1 UEFI / DSDT Requirement (`--pipa-audio`) & `QualcommPEP` Tunables

Ensure the UEFI `pipa_k-DSDT.aml` inside `Mu-pipa-qpep8250.img` (built by [`.github/workflows/build-uefi.yml`](../.github/workflows/build-uefi.yml)) includes **`--pipa-audio`** in [`acpi/make_pipa_k.py`](../acpi/make_pipa_k.py):
- Exposes `I2C1` (`QUP0 SE1 @ 0x00984000`, GSIV `0x27A`, `gcc_qupv3_wrap0_s1_clk`, `GPIO 4/5`) and `I2C3` (`QUP0 SE3 @ 0x0098C000`, GSIV `0x27C`, `gcc_qupv3_wrap0_s3_clk`, `GPIO 119/120`) in both `\_SB` and `\_SB.PEP0.BSRC` without colliding with Touch `SPI4` (`0x00990000`, GSIV `0x27D`).
- Clears legacy `\_SB.SPI4` resource claim from `\_SB.ADSP.SLM1.ADCM.AUDD._CRS` (replaced with an empty `ResourceTemplate () {}`).
- Appends the four `ACPI\PIPA8826` (`AMP0..AMP3`, `_UID 0..3`) SPB child devices (`I2C1 0x36/0x37`, `I2C3 0x34/0x35`, `GpioIo` reset GPIOs `144, 62, 6, 78`, optional `GpioInt` `129, -, 7, 92`, `_DSD` `channel`/`rx_slot`/`reset-gpio`/`i2c-addr`).
- **ADSP Memory Map Note**: `sm8250-xiaomi-pipa` `adsp_mem` (`0x8BB00000`, `0x2500000`) and squashed `qcadsp8250.mbn` ELF segments (`0x89500000..0x8BA00000`, `0x2500000`) fit inside UEFI `MemoryMapLib.c` `"PIL Reserved"` (`0x86200000..0x92700000`), while Kona `qcsubsys_ext_adsp8250.inf` defaults `MemoryReservation` to `0x1A00000` and `qcpil8250.inf` `PGCM` (`0x8BD80000..0x9A500000`) overlaps UEFI `DXE Heap` (keep this in mind when debugging ADSP PIL bring-up).
- **`QualcommPEP` (`Services\qcpep_8480\Parameters` & `qcpep8250.inx`)**:
  - `AudioKeepOn=1` (default `1`): protects/votes QUP0 wrapper clocks + `gcc_qupv3_wrap0_s1_clk`/`s3_clk` and QUP0 ICB routes without disturbing `s4_clk` (`SPI4`) or `s6_clk` (`BT UART6`).
  - `TertTdmPinInit=1` (default `1`): configures `GPIO 133` (`mi2s2_sck` func `1`), `GPIO 134` (`mi2s2_data0` func `1`), `GPIO 135` (`mi2s2_ws` func `1`), and `GPIO 137` (`mi2s2_data1` func `3`, 8 mA drive, output-high on `133`/`135`).
  - `VerboseTrace=0` (default `0`): gates verbose `KDACT` (`ICB>`/`CLK>`/`TLMM>`) `DbgPrintEx` output (set `1` for full trace logs).
  - `EnableQmpLoadState=0` (default `0`): opt-in AOP MSG RAM (`0x0C300000`) read-only QMP header probe on D0 revalidate (zero MMIO touch when `0`).

### 3.2 `pipaamp.sys` Driver (`ACPI\PIPA8826`)

[`drivers/pipaamp/pipaamp.c`](../drivers/pipaamp/pipaamp.c) (built as the 10th ARM64 driver in [`.github/workflows/qcpep8250-arm64.yml`](../.github/workflows/qcpep8250-arm64.yml)):
- Binds `ACPI\PIPA8826` (`_UID 0..3`), evaluates `_UID` / `_DSD` via `IOCTL_ACPI_EVAL_METHOD` with safe table fallback.
- Pulses each amp's active-high reset pin (`GpioIo` with direct SM8250 multi-tile TLMM fallback) and uses 16-bit big-endian ResHub SPB I2C transfers at `PASSIVE_LEVEL` under `WDFWAITLOCK` to probe `AW88261` `ID` (`0x00` -> `0x2013` / `0x2113`).
- Reads and validates `\SystemRoot\System32\drivers\aw882xx_acf.bin` (`AW_ACF_MAGIC_ID 0x0A15F908`, `CRC-8` poly `0x8C`, chunk byte-sum) for matching `DevAddr`/`DevIndex` and music profile (`0`); falls back to a safe Linux `aw88261.c` `TERTIARY_TDM_RX_0` register table (`rx_slot` `0` or `1`) if absent or invalid.
- Applies `MinVolAtten` (`0x60` = `-12.0 dB` default safety floor) and `InitialVolAtten` (clamped `>= MinVolAtten`), honors `EnableSpeakerAmp` (`1` default, `0` locks muted and rejects unmute IOCTLs with `STATUS_ACCESS_DENIED`), and preserves runtime volume & mute state across D3->D0 resume and fault auto-recovery until `IOCTL_PIPAAMP_REINIT`.
- **`PipaAmpEvtInterruptWorkItem` Fault Decoding & Bounded Auto-Recovery**: decodes `AW88261` `SYSST` (`0x01`) / `SYSINT` (`0x02`) faults (`OVP`/`UVLO`/`OTW`/`OCP`/`BSTOC`/`NOCLK` into `PIPAAMP_FAULT_*` flags) and, if a fault latches the amp off while `EnableSpeakerAmp=1` and `!Muted`, performs rate-limited recovery (reset + re-apply ACF/fallback at most once per 5 seconds), incrementing `FaultRecoveries`.
- Publishes live telemetry under `Enum\ACPI\PIPA8826\<instance>\Device Parameters`:
  `AmpChipName`, `Uid`, `ChipId`, `I2cAddr`, `Channel`, `RxSlot`, `ResetGpio`, `AcfLoaded`, `AcfRegCount`, `AmpState`, `Muted`, `EnableSpeakerAmp`, `CurrentVolAtten`, `MinVolAtten`, `FaultRecoveries`, `SysSt`, `IntStatus`, `SysCtrl`, `SysCtrl2`, `I2sCtrl1`, `I2sCtrl2`, `IrqCount`, `LastI2cStatus`.
- Exposes `\\.\PipaAmp0..3` and `GUID_DEVINTERFACE_PIPA_AMP` (`{88261001-7069-4B74-9301-50495041414D}`, defined in [`drivers/pipaamp/pipaamp_ioctl.h`](../drivers/pipaamp/pipaamp_ioctl.h)) with buffered IOCTLs:
  `IOCTL_PIPAAMP_GET_STATUS` (`0x800`), `IOCTL_PIPAAMP_SET_MUTE` (`0x801`), `IOCTL_PIPAAMP_REINIT` (`0x802`), `IOCTL_PIPAAMP_READ_REG` (`0x803`), `IOCTL_PIPAAMP_SET_VOLUME` (`0x804`, clamps `[MinVolAtten, 0x03FF]` into `AW_REG_SYSCTRL2` `0x05`), and `IOCTL_PIPAAMP_GET_VOLUME` (`0x805`, read-only `PIPAAMP_VOLUME_STATE` query returning `CurrentVolAtten`, `MinVolAtten`, `MaxVolAtten`, `Muted`, and `EnableSpeakerAmp`).

### 3.3 Windows Volume & Mute Sync Bridge (`tools/pipa-audio-sync/`)

Because the four AW88261 amplifiers are managed out-of-band over I2C by `pipaamp.sys`, [`tools/pipa-audio-sync/`](../tools/pipa-audio-sync/README.md) provides a standalone, zero-dependency Win32 C++17 bridge (`pipa-audio-sync.exe`) that synchronizes Windows master volume and mute state into `\\.\PipaAmp0..3`:
- Uses Core Audio `IMMDeviceEnumerator` + `IAudioEndpointVolumeCallback` + `IMMNotificationClient` (automatically re-binds when the default render endpoint changes, with 15 ms drag coalescing).
- Maps Windows master scalar (`0..100%`) through a logarithmic curve (`-20 * log10(scalar)`, default `48 dB` range) into AW88261 `0.125 dB` attenuation steps, strictly clamped at or above each amp's kernel `MinVolAtten` floor.
- Sets attenuation *before* unmuting (and mutes *before* parking attenuation at max `0x03FF`) to prevent pops, and skips unmuting any amp where `EnableSpeakerAmp = 0`.
- Build with `msbuild tools\pipa-audio-sync\pipa_audio_sync.vcxproj /p:Configuration=Release /p:Platform=ARM64` and install on the tablet as an Administrator:
  ```powershell
  powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools\pipa-audio-sync\install_pipa_audio_sync.ps1 -Mode Service
  # Or inspect live status / test interactively:
  pipa-audio-sync.exe --status
  pipa-audio-sync.exe --watch --verbose
  ```

---

## 4. Deployment from Windows (`phase14_audio.ps1`)

Boot the tablet into **UEFI Mass Storage** mode (`Vol Down` at the Silicium screen or `Mu-pipa-automsc.img`, and cancel any Windows format/initialize popup).

### 4.1 Full Audio Staging (`StageAll`)

Run as Administrator from `scripts\windows\`:
```bat
RUN_PHASE14_AUDIO.bat
```
Or invoke [`scripts/windows/phase14_audio.ps1`](../scripts/windows/phase14_audio.ps1) directly with explicit paths:
```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts\windows\phase14_audio.ps1 `
  -Mode StageAll `
  -AudioKeepOn 1 `
  -TertTdmPinInit 1 `
  -EnableSpeakerAmp 1 `
  -KonaBspDir C:\woa\kona_bsp `
  -DriverDir C:\woa\artifacts\pipa-drivers-arm64 `
  -StagedDriversDir C:\woa\staged_drivers
```

What `-Mode StageAll` performs:
1. Discovers the 4K-sector UFS disk dynamically (`128 / 256 / 512 GB`) via `pipa_disk_lib.ps1` and backs up `Windows\System32\config` (`LAST_CONFIG_SNAPSHOT.txt`).
2. Checks `staged_drivers\audio_pipa\qcsubsys_ext_adsp8250.cat` and auto-runs `resign_adsp_ext_win.ps1` if WDK (`Inf2Cat.exe` + `signtool.exe`) and `pipa_test_cert.pfx` are present.
3. Imports `pipa_test_cert.cer` into offline `ROOT`, `AuthRoot`, and `TrustedPublisher` stores.
4. Injects all 8 Kona Audio INFs from [`scripts/windows/batch_audio.txt`](../scripts/windows/batch_audio.txt) (`qcadcm8250`, `qcauddev8250`, `qcaudminiport_Base8250`, `qcadsprpc8250`, `qcadsprpcd8250`, `qcslimbus8250`, `qcauddev_ext8250`, `qcaudminiportMTP_Extension8250`), plus Xiaomi-signed `staged_drivers\audio_pipa\qcsubsys_ext_adsp8250.inf`, CI `qcpep8250`, and CI `pipaamp`.
5. Copies `aw882xx_acf.bin` -> `Windows\System32\drivers\aw882xx_acf.bin`.
6. Configures `AudioKeepOn=1` and `TertTdmPinInit=1` under `qcpep\Parameters` & `qcpep_8480\Parameters`, `EnableSpeakerAmp=1` under `Services\pipaamp\Parameters` + any enumerated `Enum\ACPI\PIPA8826\*\Device Parameters`, and sets `ConfigFlags=0x20` on `QCOM2519`, `QCOM250D`, `QCOM2511`, `QCOM251B`, `QCOM251D`, `QCOM2560`, `QCOM258A`, `QCOM0190`, and `PIPA8826`.
7. Installs `C:\woa_pipa_check\dump_audio.cmd` and registers `Run\PipaAudioLogs`.

### 4.2 Other `-Mode` Options

- **`AdspOnly`**: Re-signs/injects Kona `batch_audio.txt` INFs + Xiaomi `audio_pipa` ADSP extension + `qcpep8250` only.
- **`AmpOnly`**: Injects `pipaamp` + `aw882xx_acf.bin` + `qcpep8250` only.
- **`Dump`**: Updates `C:\woa_pipa_check\dump_audio.cmd`, prints offline `qcpep`/`pipaamp`/`ACPI\PIPA8826` registry telemetry, and copies `*audio*` logs from `C:\woa_pipa_check\` back to `scripts\windows\logs\audio_dump_<stamp>\`.

Additional switches: `-SkipSnapshot`, `-AutoReboot`, `-NoPause`.

---

## 5. Deployment from Linux (`stage_drivers_offline.py --audio`)

When staging onto a mounted Windows partition on Linux (e.g., `/mnt/pipa_win`), always pass `--kona-root` (so both `Drivers/` and `Extensions/` are resolved for `batch_audio.txt`):

```bash
# Dry-run preview (default)
python3 -B scripts/linux/stage_drivers_offline.py \
  --win-root /mnt/pipa_win \
  --artifacts-dir /path/to/artifacts/pipa-drivers-arm64 \
  --staged-dir /path/to/staged_drivers \
  --kona-root /path/to/kona_bsp \
  --firmware-dir /path/to/pipa_firmware \
  --audio

# Apply Audio staging + offline registry merge
sudo python3 -B scripts/linux/stage_drivers_offline.py \
  --win-root /mnt/pipa_win \
  --artifacts-dir /path/to/artifacts/pipa-drivers-arm64 \
  --staged-dir /path/to/staged_drivers \
  --kona-root /path/to/kona_bsp \
  --firmware-dir /path/to/pipa_firmware \
  --audio \
  --audio-keep-on 1 \
  --tert-tdm-pin-init 1 \
  --enable-speaker-amp 1 \
  --apply-offline-reg \
  --apply
```

> Pass `--all` to stage the full `pipa` stack (Type-C/Battery + Wi-Fi + GPU + Audio automatically whenever `staged_dir/audio_pipa` exists). Remember that `qcsubsys_ext_adsp8250.cat` inside `staged_dir/audio_pipa` must already be re-signed on Windows via `resign_adsp_ext_win.ps1` if `TestSigning` strict catalog verification requires it (though `unattend.xml` `FirstLogonCommands` also runs `pnputil /add-driver`).

---

## 6. WinDbg Capture (`pipa_audio_watch.txt`) & `dump_audio.cmd` Checklist

### 6.1 Live Kernel Capture with KDNET

1. Enable KDNET (`RUN_PHASE9_KD_ON.bat`), attach WinDbg (`50000`, key `1.2.3.4`), and boot with `fastboot boot Mu-pipa-qpep8250.img`.
2. At initial break, load [`debug/windbg/pipa_audio_watch.txt`](../debug/windbg/pipa_audio_watch.txt):
   ```text
   $$< C:\path\to\woa-pipa\debug\windbg\pipa_audio_watch.txt
   ```
   Key commands and aliases provided by `pipa_audio_watch.txt`:
   - Enables `ed nt!Kd_IHVDRIVER_Mask 0xf` and arms `sxe ld` on `pipaamp.sys`, `qcpil8250.sys`, `qcsubsys8250.sys`, `qcslimbus8250.sys`, `qcadcm8250.sys`, `qcauddev8250.sys`, `qcaudminiport8250.sys`, `qcadsprpc8250.sys`, `qcadsprpcd8250.sys` (plus `qcpep`, `qci2c8250`, `qcgpio8250`).
   - Hardware register aliases:
     * `qup0vote` (`0x00152008` `GCC_QUPV3_WRAP0_CLK_ENA`: bit 11=`0x800` `s1_clk`, bit 13=`0x2000` `s3_clk`)
     * `qup0se` (`0x0011713C` `s1_clk` CBCR, `0x0011739C` `s3_clk` CBCR)
     * `i2c1mmio` (`0x00984000`) & `i2c3mmio` (`0x0098C000`)
     * `terttdm` (`TLMM_WEST` `GPIO 133/134/135/137`: `0x0F185000`, `0x0F186000`, `0x0F187000`, `0x0F189000`)
     * `ampreset` (`GPIO 144` `0x0F190000`, `GPIO 62` `0x0F53E000`, `GPIO 6` `0x0F906000`, `GPIO 78` `0x0F94E000`)
   - Devnode & ADSP PIL verification:
     ```text
     !devnode 0 1 ACPI\PIPA8826
     !devnode 0 1 ACPI\QCOM251B
     !devnode 0 1 ACPI\QCOM251D
     !devnode 0 1 ADSP\QCOM2510
     !devnode 0 1 SLM1\QCOM2524
     !devnode 0 1 ADCM\QCOM2525
     !devnode 0 1 AUDD\QCOM252C
     !wdfkd.wdflogdump pipaamp
     ```

### 6.2 Post-Boot Verification Checklist (`C:\woa_pipa_check\dump_audio.cmd`)

Run `C:\woa_pipa_check\dump_audio.cmd` as Administrator on the tablet (or inspect auto-run logs) and check:
1. **`audio_fw_files.txt`**: Confirms `C:\Windows\System32\drivers\aw882xx_acf.bin` (`5232` bytes) is present.
2. **`audio_reg_pipaamp.txt`**: All 4 `ACPI\PIPA8826` instances (`AMP0..3`) report `AmpChipName = AW88261`, `ChipId = 0x2013` (or `0x2113`), `I2cAddr = 0x36/0x37/0x34/0x35`, `RxSlot = 1/1/0/0`, `AcfLoaded = 1`, `LastI2cStatus = 0x0`, and `AmpState = 3` (`ACTIVE` when `EnableSpeakerAmp=1`) or `2` (`MUTED` when `EnableSpeakerAmp=0`).
3. **`audio_reg_adsp.txt`**: Confirms `qcpep_8480\Parameters` has `AudioKeepOn=1` and `TertTdmPinInit=1`, and shows `QCOM251B`, `QCOM251D`, `QCOM2560`, `QCOM258A` bound to their services (`qcPILC`, `qcsubsys`, `qcadsprpc`, `qcadsprpcd`).
4. **`audio_services_status.txt`**: Verifies `qcsubsys`, `qcslimbus`, `qcadcm`, `qcauddev`, `QCAUD`, `qcadsprpc`, `qcadsprpcd`, `pipaamp`, `Audiosrv`, and `AudioEndpointBuilder` are `RUNNING`.
5. **`audio_cim_sound.txt` & `audio_pnp_audioendpoint.txt`**: Confirms active `Win32_SoundDevice` entries and Windows Audio Endpoints (`Speakers` / `Headphones` / `Microphone`).
6. **`audio_problem_devices.txt` & `audio_pnp_events.txt`**: Confirms zero audio/I2C/PIL PnP problem codes (`Code 10` / `Code 28` / `Code 43`) and zero Kernel-PnP/KMDF startup errors.

### 6.3 WCD9380 + `VA_MACRO` DMIC Microphone Readiness & On-Hardware Verification

Hardware topology from `ref_linux/sm8250-xiaomi-pipa-pipamainline.dts`:
- **WCD9380 Codec (`wcd938x`)**: Active-low reset on `TLMM GPIO 32`, powered by `vreg_s4a_1p8` + `vreg_bob` (`MICBIAS1..4` = `2.75 V`), enumerated on SoundWire **`SWR1`** (`wcd9380-rx@0,4` -> `RX_CODEC_DMA_RX_0`) and **`SWR2`** (`wcd9380-tx@0,3` -> `TX_CODEC_DMA_TX_3`), with `AMIC1..4` routed to `MIC BIAS1..3`.
- **`VA_MACRO` (`&vamacro`) DMIC Dependency**: Configured at `4.8 MHz` (`qcom,dmic-sample-rate = 4800000`, `vdd-micb-supply = vreg_bob`). Even when capture uses WCD9380 `AMIC`s, `VA_MACRO` must remain enabled on `pipa` or WCD9380 capture will fault/crash.
- **Required Windows Driver & ACDB Stack**:
  1. `qcauddev8250.inf` + `qcauddev_ext8250.inf` (`ADCM\QCOM2525`, `AUDD\QCOM2537` MBHC, `SwrSleep=0`, `WcdInstanceOffset=0`).
  2. `qcaudminiport_Base8250.inf` + `qcaudminiportMTP_Extension8250.inf` (`AUDD\QCOM252C` exposing `WaveMicIn`, `WaveMicArray1`, `WaveMicHeadset`, and `WaveSpeaker`).
  3. `qcacsp_mtp8250.inf` (`Extensions\Audio\ACDB\MTP\` — installs `Codec_cal.acdb`, `General_cal.acdb`, `Global_cal.acdb`, `Handset_cal.acdb`, `Headset_cal.acdb`, `Speaker_cal.acdb` onto `SLM1\VEN_QCOM&DEV_2524&SUBSYS_MTP*8250`).
  4. `qcpdsr.inf` (Protection Domain Service Registry for ADSP `adspr.jsn` / `adspua.jsn`).
- **On-Hardware Verification Commands (Administrator PowerShell on Tablet)**:
  ```powershell
  # 1. Confirm WCD9380 / ADCM / Miniport devnodes are OK (zero ProblemCode)
  Get-PnpDevice | Where-Object { $_.InstanceId -match 'QCOM251B|QCOM251D|QCOM2510|QCOM2524|QCOM2525|QCOM252C|QCOM2537|PIPA8826' } |
    Format-Table Status, Class, FriendlyName, InstanceId -AutoSize

  # 2. Confirm active capture (Microphone / Microphone Array) and render endpoints
  Get-PnpDevice -Class AudioEndpoint -Status OK | Format-Table FriendlyName, InstanceId -AutoSize

  # 3. Verify pipaamp quad amps & Windows master volume sync
  pipa-audio-sync.exe --status
  ```
  - Record a 5-second test clip in Windows **Sound Recorder** (or Settings -> System -> Sound -> Input -> **Test your microphone**) and verify non-zero input meter activity on `Microphone Array` (`WaveMicArray1`) / `Microphone` (`WaveMicIn`) without ADSP SSR resets in Event Viewer (`System` / `qcsubsys`).

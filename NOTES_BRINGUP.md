# Xiaomi Pad 6 (`pipa`) Windows 11 ARM64 Bring-Up Notes

## Verified Booting Recipe (Clean Desktop Boot)
- **UEFI**: `Mu-pipa-qpep8250.img` (`56cd90b` — `--pipa-touch-irq` enabled, `--pipa-hall` and `--pipa-cdsp` dropped).
- **BCD Settings on ESP (`Z:\EFI\Microsoft\Boot\BCD`)**:
  - `testsigning on`
  - `recoveryenabled No`
  - `nointegritychecks on`
- **Offline Driver Injection (`E:\`)**:
  - Inject **ONLY** the core `10_kona` subset (`qcabd`, `qcgpio8250`, `qcpmicapps8250`, `qcpmic8250`, `qcpmicext8250`, `qcpmicgpio8250`, `qcpmictcc8250`, `qcrpen8250`, `qcspmi8250`, `qckmbam8250`, `qcscm8250`, `qcadc8250`, `qcusbctcpm8250`) + `qcpep8250.inf` (from `3pipa-drivers-arm64`).
  - **Do NOT** inject all 101 `kona_bsp` drivers.
- **Known Crashing / Freezing Drivers to Exclude**:
  - `QcTrEE8250.inf` & `qcsyscache8250.inf` → `PNP_DETECTED_FATAL_ERROR (0xCA, 0xC)`.
  - `qcppx8250.inf` → `0xc0430007` (`STATUS_INVALID_IMAGE_HASH`) at boot; not needed on `pipa` (UFS storage).
  - `qcpep.wp8250.inf` & `qcpep.wd8250.inf` (stock Kona PEP) → freezes during boot loading; use `qcpep8250.inf` instead.
  - `qcsubsys8250.inf` & `qcsmmu8250.inf` → boot freeze/reboot.
- **Mass Storage Ejection**: Always use **Safely Eject** for both `E:\` and `Z:\` before unplugging to avoid `0xc000014c` (`\Windows\system32\config\system`).
- **Working `3pipa-drivers-arm64` + USB**:
  - `qcpep8250.inf`, `pipapwr.inf`, `pipafg.inf`, `ktz8866.inf`, `pipabatt.inf`, `pipabt.inf`, `pipaamp.inf`, `pipausbc.inf`, and `QcXhciFilter8250.inf` all boot cleanly and work.
- **Bluetooth (`pipabt.inf`) — Working**:
  - Install `pipabt.inf` (from `3pipa-drivers-arm64`) and copy `pipa_firmware\bt\*` (`htbtfw10.tlv`, `htbtfw20.tlv`, `htnv10.bin`, `htnv20.bin`) to `C:\Windows\System32\drivers\`.
- **PCIe & Wi-Fi (`qcppx8250.inf` + `qcwlan6800sc8180.inf`) — Working Online Install**:
  - `qcppx8250.inf` causes `0xc0430007` when injected offline, so install it **online** from inside Windows (`pnputil /add-driver qcppx8250.inf /install`).
  - Copy `pipa_firmware\wlan\qca6390_fw\*` to `C:\Windows\System32\drivers\` and run `pnputil /add-driver qcwlan6800sc8180.inf /install`.
  - Also install `qcgpi8250.inf`, `qci2c8250.inf`, `qcspi8250.inf` online (`pnputil /add-driver ... /install`) and reboot → Wi-Fi works.
  - **Note on Reboot**: Since `PcieKeepOn=0` and `WcnVoteLdo16a=0` in the `test/v2-pep` `qcpep8250` baseline, Wi-Fi (`QCA6390`) may disappear after a cold reboot; run `pnputil /scan-devices` (or re-run `pnputil /add-driver qcppx8250.inf /install ; pnputil /scan-devices`) to re-enumerate PCIe0.
- **Touch Driver (`nt36532spi.inf`)**:
  - Blocks/freezes boot when injected offline (even with `nt36532_csot.bin` and `nt36532_tianma.bin` in `C:\Windows\System32\drivers\`). Needs further debugging before enabling.

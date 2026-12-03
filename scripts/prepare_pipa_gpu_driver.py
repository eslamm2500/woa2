#!/usr/bin/env python3
"""Prepare Xiaomi Pad 6 (pipa) Adreno 650 / Display / Venus GPU driver package and Phase 3 _DEP drivers.

Stages Qualcomm Kona BSP graphics/dependency drivers into local non-git directories
under --out-dir (default: <woa-root>/staged_drivers):
  - qcdx8250_pipa/: DXKM driver files with Xiaomi-signed qcdxkmsuc8250.mbn and
    qcvss8250.mbn squashed via pil_squash, plus pipa_panel_gop_handoff.reg and
    resign_qcdx8250_win.ps1.
  - gpu_deps_pipa/: Phase 3 _DEP driver directories from kona_bsp/Drivers/.
  - gpu_zap_fw/: Split Xiaomi a650_zap.{mdt,b00,b01,b02} firmware blobs for pipagpu.sys.
  - kona_orig_mbn/: Backup of the original Kona .mbn firmware blobs before replacement.
"""

import sys

sys.dont_write_bytecode = True

import argparse
import hashlib
import os
import shutil

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import pil_squash  # noqa: E402

DEFAULT_WOA_ROOT = "/run/media/eslam/linux/woa"

ZAP_FW_FILES = (
    "a650_zap.mdt",
    "a650_zap.b00",
    "a650_zap.b01",
    "a650_zap.b02",
)

GPU_DEP_DIRS = (
    "SOC/TrEE",
    "SOC/System/CacheController",
    "SOC/HexagonLoader",
    "SOC/SMMU",
    "SOC/IOMMU",
    "SOC/ResetPower/ResetProtectionEnabler",
    "SOC/System/SCM",
    "Subsystems/CombinedSubsystem",
)

# SoftwareComponent packages referenced by qcdx8250.inf AddComponent (no .sys file, DLLs only)
GPU_SWC_DIRS = (
    "Graphics/QDCM",
)

REQUIRED_QCDX_VIDEO_AND_UMD = (
    "qcdx11arm64xum8250.dll",
    "qcdx12arm64xum8250.dll",
    "qcvk_icd_arm64x.json",
    "qcvkarm64xum.dll",
    "OpenCL_adreno.dll",
    "qcvidencarm64xmfth2648250.dll",
    "qcvidencarm64xmfthevc8250.dll",
    "qcvidencarm64xum8250.dll",
)

PIPA_PANEL_GOP_HANDOFF_REG = """Windows Registry Editor Version 5.00\r
\r
; Xiaomi Pad 6 (pipa / SM8250-AC) GPU, Dual-DSI Panel & UEFI GOP Handoff Tweaks\r
; Panel hardware (from vendor_boot/dtbo & xbl.elf):\r
;   M82 CSOT (36_02_0a) / Tianma (42_02_0b) 1800x2880 24bpp Dual-DSI 4-lane D-PHY Video Mode (DSC 1.1)\r
;   Active timings: 1800x2880, HFP=100, HBP=46, HPW=2, VFP=26, VBP=214, VPW=2\r
;   Supported DFPS refresh rates: 30 / 48 / 50 / 60 / 90 / 120 / 144 Hz (60Hz=0x3C0000, 120Hz=0x780000, 144Hz=0x900000)\r
;   UEFI GOP framebuffer: 0x9C000000 (36 MiB), Backlight: KTZ8866 @ i2c11:0x11\r
;\r
; Online usage (on booted tablet):  reg import pipa_panel_gop_handoff.reg\r
; Offline usage: phase11_gpu_stack.ps1 -Stage Gpu remaps SYSTEM\\CurrentControlSet -> PIPA_SYS\\ControlSet001\r
\r
; Stage 5a safety guard: keep UEFI-GOP-initialized mdss_core_gdsc & disp_cc_mdss_* clocks ON across idle transitions.\r
; Set both qcpep and qcpep_8480 service keys; switch to 0 in Stage 5b once display handoff is verified.\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\qcpep\\Parameters]\r
"GpuDisplayKeepOn"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\qcpep_8480\\Parameters]\r
"GpuDisplayKeepOn"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers]\r
"DisableVersionMismatchCheck"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\QCDX\\Parameters]\r
"KeepUefiBuffer"=dword:00000001\r
"ForceSeamlessBootTransition"=dword:00000001\r
; Keep external DP disabled during initial Stage 5a panel bring-up; set to 0 when testing USB-C DP Alt-Mode.\r
"DisableExternal"=dword:00000001\r
"DisableMPO"=dword:00000000\r
"MPORotationSupported"=dword:00000001\r
"EnableIndependentFlip"=dword:00000001\r
; Ensure Venus hardware video decode/encode MFTs (qcvss8250.mbn + qcvidenc*) stay enabled.\r
"DisableVideo"=dword:00000000\r
"allowDrmAbove1080p"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\QCDX\\Miniport\\PanelOverride]\r
"Width"=dword:00000708\r
"Height"=dword:00000b40\r
"Display"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\QCDX\\Miniport\\DISPLAY]\r
; 120 Hz Q16.16 = 0x00780000 (60 Hz = 0x003c0000, 144 Hz = 0x00900000)\r
"DSIRefreshRate"=dword:00780000\r
"DSIDynamicRefreshRates"="60,120,144"\r
"DSIDSCEnable"=dword:00000001\r
"DSILanes"=dword:00000004\r
"DisableDCVS"=dword:00000000\r
"DisableCABL0"=dword:00000001\r
"DisableSBC0"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\QCDX\\Miniport\\BACKLIGHT]\r
; Backlight is driven externally via I2C KTZ8866 (ktz8866.sys / \\\\.\\PipaBacklight), not PMIC WLED/PWM.\r
"BacklightType"=dword:00000000\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\QCDX\\Miniport\\DISPLAY\\Config]\r
"PanelCfg1BrightnessMinLuminance"=dword:000000c8\r
"PanelCfg1BrightnessMaxLuminance"=dword:0004e1e2\r
"""

RESIGN_QCDX8250_WIN_PS1 = """# Regenerate and test-sign qcdx8250.cat (and qcdx_ffu8250.cat if present) after replacing
# qcdxkmsuc8250.mbn and qcvss8250.mbn with Xiaomi-signed firmware.
# Must be run on Windows with Windows SDK/WDK installed before installing qcdx8250.inf.
param(
  [string]$CertPfx = '',
  [string]$CertPassword = 'pipa',
  [string]$DriverDir = $PSScriptRoot
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path (Join-Path $DriverDir 'qcdx8250.inf'))) {
  throw "qcdx8250.inf not found in $DriverDir"
}

$kitsRoots = @()
$pf86 = ${env:ProgramFiles(x86)}
if ($pf86) { $kitsRoots += (Join-Path $pf86 'Windows Kits\\10') }
if ($env:ProgramFiles) { $kitsRoots += (Join-Path $env:ProgramFiles 'Windows Kits\\10') }

$inf2cat = $null
$signtool = $null
foreach ($kits in $kitsRoots) {
  $binDir = Join-Path $kits 'bin'
  if (-not (Test-Path $binDir)) { continue }
  if (-not $inf2cat) {
    $inf2cat = Get-ChildItem $binDir -Recurse -File -Filter 'Inf2Cat.exe' -ErrorAction SilentlyContinue |
      Where-Object { $_.FullName -match '\\\\x86\\\\' } | Sort-Object FullName | Select-Object -Last 1
    if (-not $inf2cat) {
      $inf2cat = Get-ChildItem $binDir -Recurse -File -Filter 'Inf2Cat.exe' -ErrorAction SilentlyContinue |
        Sort-Object FullName | Select-Object -Last 1
    }
  }
  if (-not $signtool) {
    $signtool = Get-ChildItem $binDir -Recurse -File -Filter 'signtool.exe' -ErrorAction SilentlyContinue |
      Where-Object { $_.FullName -match '\\\\x64\\\\' } | Sort-Object FullName | Select-Object -Last 1
    if (-not $signtool) {
      $signtool = Get-ChildItem $binDir -Recurse -File -Filter 'signtool.exe' -ErrorAction SilentlyContinue |
        Sort-Object FullName | Select-Object -Last 1
    }
  }
}

if (-not $inf2cat) {
  throw 'Inf2Cat.exe not found under Windows Kits\\10\\bin. Install Windows WDK first.'
}
if (-not $signtool) {
  throw 'signtool.exe not found under Windows Kits\\10\\bin. Install Windows SDK/WDK first.'
}

if (-not $CertPfx) {
  $parent1 = Split-Path $DriverDir -Parent
  $parent2 = Split-Path $parent1 -Parent
  $candidates = @(
    (Join-Path $DriverDir 'pipa_test_cert.pfx'),
    (Join-Path $parent1 'pipa_test_cert.pfx'),
    (Join-Path $parent1 'artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'pipa_test_cert.pfx'),
    (Join-Path $parent2 'artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'woa-pipa\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'woa-pipa\\artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'woa-pipa\\scripts\\windows\\pipa_test_cert.pfx')
  )
  foreach ($cand in $candidates) {
    if (Test-Path $cand) {
      $CertPfx = (Resolve-Path $cand).Path
      break
    }
  }
}

if (-not $CertPfx -or -not (Test-Path $CertPfx)) {
  throw 'pipa_test_cert.pfx not found. Pass -CertPfx <path> or place pipa_test_cert.pfx from CI pipa-drivers-arm64 nearby.'
}

# Back up original catalogs once before regenerating
$catBackupDir = Join-Path (Split-Path $DriverDir -Parent) 'kona_orig_mbn'
New-Item -ItemType Directory -Force $catBackupDir | Out-Null
foreach ($catName in @('qcdx8250.cat', 'qcdx_ffu8250.cat')) {
  $srcCat = Join-Path $DriverDir $catName
  $dstCat = Join-Path $catBackupDir $catName
  if ((Test-Path $srcCat) -and -not (Test-Path $dstCat)) {
    Copy-Item $srcCat $dstCat -Force
  }
}

Write-Host "Using Inf2Cat : $($inf2cat.FullName)" -ForegroundColor Cyan
Write-Host "Using signtool: $($signtool.FullName)" -ForegroundColor Cyan
Write-Host "Using CertPfx : $CertPfx" -ForegroundColor Cyan

Push-Location $DriverDir
try {
  & $inf2cat.FullName /driver:. /os:10_NI_ARM64 /uselocaltime
  if ($LASTEXITCODE -ne 0) {
    throw "Inf2Cat.exe failed with exit code $LASTEXITCODE"
  }

  $cats = Get-ChildItem $DriverDir -File -Filter '*.cat'
  if (-not $cats) {
    throw "No .cat files produced by Inf2Cat in $DriverDir"
  }
  foreach ($cat in $cats) {
    Write-Host "Signing $($cat.Name)..." -ForegroundColor Yellow
    & $signtool.FullName sign /fd sha256 /f $CertPfx /p $CertPassword $cat.FullName
    if ($LASTEXITCODE -ne 0) {
      throw "signtool.exe failed on $($cat.Name) with exit code $LASTEXITCODE"
    }
    $sig = Get-AuthenticodeSignature $cat.FullName
    if (-not $sig.SignerCertificate) {
      throw "Signature missing after signing $($cat.Name)"
    }
    Write-Host "  Signed OK: $($cat.Name) | Thumbprint=$($sig.SignerCertificate.Thumbprint) | Subject=$($sig.SignerCertificate.Subject)" -ForegroundColor Green
  }
} finally {
  Pop-Location
}
"""


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def resolve_path(woa_root: str, val: str) -> str:
    return val if os.path.isabs(val) else os.path.join(woa_root, val)


def copy_dir_files(src_dir: str, dst_dir: str) -> int:
    os.makedirs(dst_dir, exist_ok=True)
    count = 0
    for entry in sorted(os.listdir(src_dir)):
        src_path = os.path.join(src_dir, entry)
        dst_path = os.path.join(dst_dir, entry)
        if os.path.isdir(src_path):
            shutil.copytree(src_path, dst_path, dirs_exist_ok=True)
            count += 1
        elif os.path.isfile(src_path):
            shutil.copy2(src_path, dst_path)
            count += 1
    return count


def stage_qcdx8250(fw_dir: str, kona_root: str, out_dir: str) -> str:
    dxkm_src = os.path.join(kona_root, "Drivers", "Graphics", "DXKM")
    if not os.path.isdir(dxkm_src):
        raise FileNotFoundError(f"Missing Kona DXKM directory: {dxkm_src}")
    if not os.path.isfile(os.path.join(dxkm_src, "qcdx8250.inf")):
        raise FileNotFoundError(f"Missing qcdx8250.inf in {dxkm_src}")

    zap_mdt = os.path.join(fw_dir, "gpu", "a650_zap.mdt")
    zap_elf = os.path.join(fw_dir, "gpu", "a650_zap.elf")
    venus_mdt = os.path.join(fw_dir, "video", "venus.mdt")
    venus_ref_mbn = os.path.join(fw_dir, "video", "qcvss8250.mbn")
    for req in (zap_mdt, venus_mdt):
        if not os.path.isfile(req):
            raise FileNotFoundError(f"Missing Xiaomi split firmware header: {req}")

    qcdx_dst = os.path.join(out_dir, "qcdx8250_pipa")
    orig_backup_dir = os.path.join(out_dir, "kona_orig_mbn")
    os.makedirs(qcdx_dst, exist_ok=True)
    os.makedirs(orig_backup_dir, exist_ok=True)

    # Back up original Kona .mbn files before overwriting them in staging
    orig_hashes = {}
    for mbn_name in ("qcdxkmsuc8250.mbn", "qcvss8250.mbn"):
        src_mbn = os.path.join(dxkm_src, mbn_name)
        if not os.path.isfile(src_mbn):
            raise FileNotFoundError(f"Missing original Kona firmware in DXKM: {src_mbn}")
        orig_hashes[mbn_name] = sha256_file(src_mbn)
        shutil.copy2(src_mbn, os.path.join(orig_backup_dir, mbn_name))
    print(f"Backed up original Kona .mbn files to {orig_backup_dir}")

    copied = copy_dir_files(dxkm_src, qcdx_dst)
    print(f"Staged {copied} entries from {dxkm_src} -> {qcdx_dst}")

    out_zap = os.path.join(qcdx_dst, "qcdxkmsuc8250.mbn")
    out_venus = os.path.join(qcdx_dst, "qcvss8250.mbn")

    pil_squash.squash(zap_mdt, out_zap)
    pil_squash.validate_elf(out_zap)

    pil_squash.squash(venus_mdt, out_venus)
    pil_squash.validate_elf(out_venus)

    zap_sha = sha256_file(out_zap)
    venus_sha = sha256_file(out_venus)

    if os.path.isfile(zap_elf):
        elf_sha = sha256_file(zap_elf)
        if zap_sha != elf_sha:
            raise RuntimeError(
                f"SHA-256 mismatch for qcdxkmsuc8250.mbn ({zap_sha}) vs {zap_elf} ({elf_sha})"
            )
        print(f"Verified qcdxkmsuc8250.mbn SHA-256 matches a650_zap.elf ({zap_sha})")

    if os.path.isfile(venus_ref_mbn):
        ref_sha = sha256_file(venus_ref_mbn)
        if venus_sha != ref_sha:
            raise RuntimeError(
                f"SHA-256 mismatch for qcvss8250.mbn ({venus_sha}) vs {venus_ref_mbn} ({ref_sha})"
            )
        print(f"Verified qcvss8250.mbn SHA-256 matches reference ({venus_sha})")

    if zap_sha == orig_hashes["qcdxkmsuc8250.mbn"]:
        raise RuntimeError("qcdxkmsuc8250.mbn still matches original Kona hash after squash")
    if venus_sha == orig_hashes["qcvss8250.mbn"]:
        raise RuntimeError("qcvss8250.mbn still matches original Kona hash after squash")

    reg_path = os.path.join(qcdx_dst, "pipa_panel_gop_handoff.reg")
    with open(reg_path, "wb") as f:
        f.write(PIPA_PANEL_GOP_HANDOFF_REG.encode("ascii"))

    resign_path = os.path.join(qcdx_dst, "resign_qcdx8250_win.ps1")
    with open(resign_path, "wb") as f:
        f.write(RESIGN_QCDX8250_WIN_PS1.replace("\n", "\r\n").encode("ascii"))

    print(f"Generated {reg_path}")
    print(f"Generated {resign_path}")
    return qcdx_dst


def stage_gpu_deps(kona_root: str, out_dir: str) -> str:
    drivers_root = os.path.join(kona_root, "Drivers")
    if not os.path.isdir(drivers_root):
        raise FileNotFoundError(f"Missing Kona Drivers root: {drivers_root}")

    deps_dst = os.path.join(out_dir, "gpu_deps_pipa")
    os.makedirs(deps_dst, exist_ok=True)

    for rel in GPU_DEP_DIRS:
        src_dir = os.path.join(drivers_root, rel)
        if not os.path.isdir(src_dir):
            raise FileNotFoundError(f"Missing Kona _DEP driver directory: {src_dir}")
        infs = [n for n in os.listdir(src_dir) if n.lower().endswith(".inf")]
        if not infs:
            raise RuntimeError(f"No .inf file found in _DEP directory: {src_dir}")
        dst_dir = os.path.join(deps_dst, rel)
        copied = copy_dir_files(src_dir, dst_dir)
        print(f"Staged _DEP {rel} ({copied} files, INFs={infs}) -> {dst_dir}")

    for rel in GPU_SWC_DIRS:
        src_dir = os.path.join(drivers_root, rel)
        if not os.path.isdir(src_dir):
            print(f"Note: optional SoftwareComponent directory not found: {src_dir}")
            continue
        infs = [n for n in os.listdir(src_dir) if n.lower().endswith(".inf")]
        if not infs:
            raise RuntimeError(f"No .inf file found in SoftwareComponent directory: {src_dir}")
        dst_dir = os.path.join(deps_dst, rel)
        copied = copy_dir_files(src_dir, dst_dir)
        print(f"Staged SWC {rel} ({copied} entries, INFs={infs}) -> {dst_dir}")

    return deps_dst


def stage_gpu_zap_fw(fw_dir: str, out_dir: str) -> str:
    gpu_fw_src = os.path.join(fw_dir, "gpu")
    if not os.path.isdir(gpu_fw_src):
        raise FileNotFoundError(f"Missing Xiaomi GPU firmware directory: {gpu_fw_src}")

    zap_dst = os.path.join(out_dir, "gpu_zap_fw")
    os.makedirs(zap_dst, exist_ok=True)
    for fname in ZAP_FW_FILES:
        src_path = os.path.join(gpu_fw_src, fname)
        if not os.path.isfile(src_path) or os.path.getsize(src_path) == 0:
            raise FileNotFoundError(f"Missing or empty GPU Zap firmware file: {src_path}")
        shutil.copy2(src_path, os.path.join(zap_dst, fname))

    print(f"Staged {len(ZAP_FW_FILES)} Zap firmware files ({gpu_fw_src}) -> {zap_dst}")
    return zap_dst


def verify_staged_outputs(qcdx_dst: str, deps_dst: str, zap_dst: str) -> None:
    required_qcdx = (
        "qcdx8250.inf",
        "qcdx8250.cat",
        "qcdxkm8250.sys",
        "qcdxkmsuc8250.mbn",
        "qcvss8250.mbn",
        "pipa_panel_gop_handoff.reg",
        "resign_qcdx8250_win.ps1",
    )
    for name in required_qcdx + REQUIRED_QCDX_VIDEO_AND_UMD:
        p = os.path.join(qcdx_dst, name)
        if not os.path.isfile(p) or os.path.getsize(p) == 0:
            raise RuntimeError(f"Staged file missing or empty: {p}")

    pil_squash.validate_elf(os.path.join(qcdx_dst, "qcdxkmsuc8250.mbn"))
    pil_squash.validate_elf(os.path.join(qcdx_dst, "qcvss8250.mbn"))

    for rel in GPU_DEP_DIRS:
        d = os.path.join(deps_dst, rel)
        if not os.path.isdir(d):
            raise RuntimeError(f"Staged _DEP dir missing: {d}")
        files = os.listdir(d)
        if not any(f.lower().endswith(".inf") for f in files):
            raise RuntimeError(f"No .inf in staged _DEP dir: {d}")
        if not any(f.lower().endswith(".sys") for f in files):
            raise RuntimeError(f"No .sys in staged _DEP dir: {d}")

    for rel in GPU_SWC_DIRS:
        d = os.path.join(deps_dst, rel)
        if not os.path.isdir(d):
            continue
        all_files = []
        for _, _, fnames in os.walk(d):
            all_files.extend(fnames)
        if not any(f.lower().endswith(".inf") for f in all_files):
            raise RuntimeError(f"No .inf in staged SWC dir: {d}")
        if not any(f.lower().endswith(".dll") for f in all_files):
            raise RuntimeError(f"No .dll in staged SWC dir: {d}")

    if not os.path.isdir(zap_dst):
        raise RuntimeError(f"Staged Zap firmware dir missing: {zap_dst}")
    for fname in ZAP_FW_FILES:
        zp = os.path.join(zap_dst, fname)
        if not os.path.isfile(zp) or os.path.getsize(zp) == 0:
            raise RuntimeError(f"Staged Zap firmware file missing or empty: {zp}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--woa-root",
        default=DEFAULT_WOA_ROOT,
        help=f"Workspace root containing firmware, kona_bsp, and staged_drivers (default: {DEFAULT_WOA_ROOT})",
    )
    ap.add_argument(
        "--fw-dir",
        default="pipa_firmware",
        help="Xiaomi pipa firmware directory (relative to --woa-root or absolute)",
    )
    ap.add_argument(
        "--kona-root",
        default="kona_bsp",
        help="Kona BSP root directory (relative to --woa-root or absolute)",
    )
    ap.add_argument(
        "--out-dir",
        default="staged_drivers",
        help="Output staging directory (relative to --woa-root or absolute)",
    )
    args = ap.parse_args()

    woa_root = os.path.abspath(args.woa_root)
    fw_dir = resolve_path(woa_root, args.fw_dir)
    kona_root = resolve_path(woa_root, args.kona_root)
    out_dir = resolve_path(woa_root, args.out_dir)

    qcdx_dst = stage_qcdx8250(fw_dir, kona_root, out_dir)
    deps_dst = stage_gpu_deps(kona_root, out_dir)
    zap_dst = stage_gpu_zap_fw(fw_dir, out_dir)
    verify_staged_outputs(qcdx_dst, deps_dst, zap_dst)

    print("\nStaging complete and verified:")
    print(f"  GPU driver : {qcdx_dst}")
    print(f"  GPU _DEPs  : {deps_dst}")
    print(f"  GPU Zap FW : {zap_dst}")
    print("  IMPORTANT  : Run resign_qcdx8250_win.ps1 on Windows with WDK before installing qcdx8250.inf.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

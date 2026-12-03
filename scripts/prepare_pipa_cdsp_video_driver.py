#!/usr/bin/env python3
"""Prepare Xiaomi Pad 6 (pipa / SM8250-AC) Hexagon 698 CDSP (AI), Venus Video, and SoC driver package.

Extracts Xiaomi-signed CDSP split firmware (cdsp.mdt, cdsp.b*, cdsp*.jsn) — plus
any optional SLPI/NPU/SPSS/Venus split firmware present — from NON-HLOS.bin
(directly via --non-hlos or streamed from a stock fastboot .tgz via --rom-tgz)
into <fw-dir>/{cdsp,video,slpi,npu,spss}/, backs up original Qualcomm Kona
firmware/catalog payloads into <out-dir>/kona_orig_mbn/, and stages
<out-dir>/cdsp_video_pipa/ with:
  - cdsp_ext/      : Kona Extensions/Subsystems/Compute/ with Xiaomi-signed
                     qccdsp8250.mbn squashed from cdsp.mdt via pil_squash,
                     plus CDSP/ FastRPC shells & AI/VPP libraries.
  - venus_fw/      : Xiaomi-signed qcvss8250.mbn squashed from venus.mdt via
                     pil_squash (for Venus hardware H.264/HEVC/VP9 decode/encode).
  - slpi_ext/      : (Optional, if slpi.mdt is present) Kona Extensions/Subsystems/Sensors/
                     with Xiaomi-signed qcslpi8250.mbn.
  - npu_fw/        : (Optional, if npu.mdt is present) Xiaomi-signed qcnpu8250.mbn.
  - soc_drivers/   : Unmodified Qualcomm-signed Kona BSP drivers for CombinedSubsystem,
                     FastRPC (qcadsprpc + libcdsprpc.dll / qcadsprpcd), HexagonLoader
                     (qcpil8250), PDR (qcpdsr), ConnectionSecurity, TrEE, SCM, SMMU,
                     IOMMU, CacheController (LLCC), BusAccessModule, GLINK, TFTP,
                     ResetProtectionEnabler, ADC/Thermal, BCL, and SecurityProcessor.
  - pipa_pil_soc_safe.reg : Safe pipa PIL memory map & PEP EPSS/QMP registry helper.
  - resign_cdsp_video_win.ps1 : Windows WDK Inf2Cat + signtool re-signing script for
                     modified extension catalogs (qcsubsys_ext_cdsp8250.cat, and
                     qcsubsys_ext_scss8250.cat if staged).
  - manifest.json  : Machine-readable inventory of squashed ELFs, load ranges, and INFs.
"""

import sys

sys.dont_write_bytecode = True

import argparse
import hashlib
import json
import os
import re
import shutil
import tempfile
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import pil_squash  # noqa: E402
import prepare_pipa_audio_driver as audio_prep  # noqa: E402

DEFAULT_WOA_ROOT = "/run/media/eslam/linux/woa"

# Core Kona BSP SoC / Subsystem / FastRPC / Crypto / Thermal / Security drivers
SOC_DRIVER_DIRS: Tuple[str, ...] = (
    "Subsystems/CombinedSubsystem",
    "Subsystems/ProtectionDomainServiceRegistry",
    "Subsystems/ConnectionSecurity",
    "Audio/RPC/ADSPRPC",
    "Audio/RPC/ADSPRPCD",
    "SOC/HexagonLoader",
    "SOC/TrEE",
    "SOC/System/SCM",
    "SOC/System/CacheController",
    "SOC/System/BusAccessModule",
    "SOC/SMMU",
    "SOC/IOMMU",
    "SOC/Buses/GLINK",
    "SOC/Transports",
    "SOC/ResetPower/ResetProtectionEnabler",
    "SOC/VoltageCurrentMonitoring",
    "Battery/BatteryCurrentLimiter",
    "SecurityProcessor",
)

# Video MFTs shipped inside Kona Graphics/DXKM alongside qcvss8250.mbn
DXKM_VIDEO_MFT_PREFIX = "qcvidenc"

PIPA_PIL_SOC_SAFE_REG = """Windows Registry Editor Version 5.00\r
\r
; Xiaomi Pad 6 (pipa / SM8250-AC) Safe PIL & SoC/PEP Configuration\r
; Pipa UEFI MemoryMapLib PIL Reserved window: 0x86200000 .. 0x92700000\r
; Pipa DTS reserved-memory carveouts:\r
;   video_mem (Venus)  : 0x86E00000, size 0x00500000 (5 MiB)\r
;   cdsp_mem  (CDSP)   : 0x87800000, size 0x01400000 (20 MiB)\r
;   slpi_mem  (SLPI)   : 0x88C00000, size 0x02F00000 (47 MiB)\r
;   adsp_mem  (ADSP)   : 0x8BB00000, size 0x02500000 (37 MiB)\r
;   spss_mem  (SPSS)   : 0x8E000000, size 0x00100000 (1 MiB)\r
;   npu_mem   (NPU)    : 0x86900000, size 0x00500000 (5 MiB)\r
;\r
; Online usage: reg import pipa_pil_soc_safe.reg\r
; Offline usage: applied by phase16_soc_ai_video.ps1 into PIPA_SYS\\ControlSet001\r
\r
; Enable EPSS 3-cluster CPU DVFS (Silver 1.80 GHz / Gold 2.42 GHz / Prime 3.19 GHz)\r
; and AOP QMP subsystem load-state notifications in qcpep8250.\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\qcpep\\Parameters]\r
"EnableCpuDvfs"=dword:00000001\r
"EnableQmpLoadState"=dword:00000001\r
\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\qcpep_8480\\Parameters]\r
"EnableCpuDvfs"=dword:00000001\r
"EnableQmpLoadState"=dword:00000001\r
\r
; Keep CDSP restart disabled during initial bring-up so a subsystem fault does not loop.\r
[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\qcsubsys\\Parameters]\r
"CdspRestartEnabled"=dword:00000000\r
"SpssRestartEnabled"=dword:00000000\r
"""

RESIGN_CDSP_VIDEO_WIN_PS1 = """# Regenerate and test-sign modified extension catalogs in cdsp_video_pipa
# (cdsp_ext\\qcsubsys_ext_cdsp8250.cat, and slpi_ext\\qcsubsys_ext_scss8250.cat if present)
# after replacing qccdsp8250.mbn (and optional qcslpi8250.mbn) with Xiaomi-signed firmware.
# Optionally pass -SyncVenusToQcdx to also copy venus_fw\\qcvss8250.mbn into ..\\qcdx8250_pipa
# and re-sign qcdx8250.cat.
# Must be run on Windows with Windows SDK/WDK installed before installing the extension INFs.
param(
  [string]$CertPfx = '',
  [string]$CertPassword = 'pipa',
  [string]$StageRoot = $PSScriptRoot,
  [switch]$SyncVenusToQcdx
)

$ErrorActionPreference = 'Stop'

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
  $parent1 = Split-Path $StageRoot -Parent
  $parent2 = Split-Path $parent1 -Parent
  $candidates = @(
    (Join-Path $StageRoot 'pipa_test_cert.pfx'),
    (Join-Path $parent1 'pipa_test_cert.pfx'),
    (Join-Path $parent1 'artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent1 'ci_artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'pipa_test_cert.pfx'),
    (Join-Path $parent2 'artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'ci_artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'woa-pipa\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'woa-pipa\\artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
    (Join-Path $parent2 'woa-pipa\\ci_artifacts\\pipa-drivers-arm64\\pipa_test_cert.pfx'),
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

$catBackupDir = Join-Path (Split-Path $StageRoot -Parent) 'kona_orig_mbn'
New-Item -ItemType Directory -Force $catBackupDir | Out-Null

function Resign-DriverDir([string]$Dir, [string]$RequiredInf) {
  if (-not (Test-Path (Join-Path $Dir $RequiredInf))) {
    throw "$RequiredInf not found in $Dir"
  }
  $origCats = Get-ChildItem $Dir -File -Filter '*.cat' -ErrorAction SilentlyContinue
  foreach ($c in $origCats) {
    $dst = Join-Path $catBackupDir $c.Name
    if (-not (Test-Path $dst)) {
      Copy-Item $c.FullName $dst -Force
    }
  }
  Write-Host "Re-signing $Dir ($RequiredInf)..." -ForegroundColor Cyan
  Push-Location $Dir
  try {
    & $inf2cat.FullName /driver:. /os:10_NI_ARM64 /uselocaltime
    if ($LASTEXITCODE -ne 0) {
      throw "Inf2Cat.exe failed in $Dir with exit code $LASTEXITCODE"
    }
    $cats = Get-ChildItem $Dir -File -Filter '*.cat'
    if (-not $cats) {
      throw "No .cat files produced by Inf2Cat in $Dir"
    }
    foreach ($cat in $cats) {
      Write-Host "  Signing $($cat.Name)..." -ForegroundColor Yellow
      & $signtool.FullName sign /fd sha256 /f $CertPfx /p $CertPassword $cat.FullName
      if ($LASTEXITCODE -ne 0) {
        throw "signtool.exe failed on $($cat.Name) with exit code $LASTEXITCODE"
      }
      $sig = Get-AuthenticodeSignature $cat.FullName
      if (-not $sig.SignerCertificate) {
        throw "Signature missing after signing $($cat.Name)"
      }
      Write-Host "  Signed OK: $($cat.Name) | Thumbprint=$($sig.SignerCertificate.Thumbprint)" -ForegroundColor Green
    }
  } finally {
    Pop-Location
  }
}

Write-Host "Using Inf2Cat : $($inf2cat.FullName)" -ForegroundColor Cyan
Write-Host "Using signtool: $($signtool.FullName)" -ForegroundColor Cyan
Write-Host "Using CertPfx : $CertPfx" -ForegroundColor Cyan

$cdspDir = Join-Path $StageRoot 'cdsp_ext'
Resign-DriverDir $cdspDir 'qcsubsys_ext_cdsp8250.inf'

$slpiDir = Join-Path $StageRoot 'slpi_ext'
if (Test-Path (Join-Path $slpiDir 'qcsubsys_ext_scss8250.inf')) {
  Resign-DriverDir $slpiDir 'qcsubsys_ext_scss8250.inf'
}

if ($SyncVenusToQcdx) {
  $venusSrc = Join-Path $StageRoot 'venus_fw\\qcvss8250.mbn'
  $qcdxDir = Join-Path (Split-Path $StageRoot -Parent) 'qcdx8250_pipa'
  if (-not (Test-Path $venusSrc)) {
    throw "Missing squashed Venus firmware: $venusSrc"
  }
  if (-not (Test-Path (Join-Path $qcdxDir 'qcdx8250.inf'))) {
    throw "qcdx8250_pipa not found at $qcdxDir (run prepare_pipa_gpu_driver.py first)"
  }
  Copy-Item $venusSrc (Join-Path $qcdxDir 'qcvss8250.mbn') -Force
  Resign-DriverDir $qcdxDir 'qcdx8250.inf'
}

Write-Host "All requested catalogs re-signed successfully." -ForegroundColor Green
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


def copy_missing_tree(src_dir: str, dst_dir: str) -> int:
    os.makedirs(dst_dir, exist_ok=True)
    copied = 0
    for root, _, files in os.walk(src_dir):
        rel_root = os.path.relpath(root, src_dir)
        dst_root = dst_dir if rel_root == "." else os.path.join(dst_dir, rel_root)
        os.makedirs(dst_root, exist_ok=True)
        for fname in sorted(files):
            src_path = os.path.join(root, fname)
            dst_path = os.path.join(dst_root, fname)
            if not os.path.exists(dst_path):
                shutil.copy2(src_path, dst_path)
                copied += 1
    return copied


def inspect_elf_load_range(mbn_path: str) -> Dict[str, object]:
    """Return ELF class, segment count, and physical PT_LOAD [min_paddr, max_end]."""
    with open(mbn_path, "rb") as f:
        data = f.read()
    is_64, _, phoff, phentsize, phnum = pil_squash.parse_ehdr(data)
    min_pa: Optional[int] = None
    max_pa: Optional[int] = None
    load_segs = 0
    for i in range(phnum):
        p_type, _, _, _, p_paddr, p_filesz, p_memsz = pil_squash.parse_phdr(
            data, phoff + i * phentsize, is_64
        )
        if p_type == pil_squash.PT_LOAD and p_memsz > 0:
            load_segs += 1
            if min_pa is None or p_paddr < min_pa:
                min_pa = p_paddr
            end = p_paddr + p_memsz
            if max_pa is None or end > max_pa:
                max_pa = end
    return {
        "elf_bits": 64 if is_64 else 32,
        "phnum": phnum,
        "pt_load_segments": load_segs,
        "size_bytes": len(data),
        "min_paddr": f"{min_pa:#010x}" if min_pa is not None else None,
        "max_paddr_end": f"{max_pa:#010x}" if max_pa is not None else None,
        "span_bytes": (max_pa - min_pa) if (min_pa is not None and max_pa is not None) else 0,
        "sha256": sha256_file(mbn_path),
    }


def validate_split_dir(subsys_dir: str, prefix: str) -> Tuple[bool, List[str]]:
    """Verify <prefix>.mdt and all required <prefix>.bNN segments exist in subsys_dir."""
    mdt_path = os.path.join(subsys_dir, f"{prefix}.mdt")
    if not os.path.isfile(mdt_path):
        return False, [f"missing {prefix}.mdt"]

    with open(mdt_path, "rb") as f:
        mdt_data = f.read()
    try:
        is_64, _, phoff, phentsize, phnum = pil_squash.parse_ehdr(mdt_data)
    except ValueError as exc:
        return False, [f"invalid {prefix}.mdt header: {exc}"]

    if phnum == 0:
        return False, [f"{prefix}.mdt has 0 program headers"]

    ph0 = pil_squash.parse_phdr(mdt_data, phoff, is_64)
    hash_offset = ph0[5]
    missing: List[str] = []
    for i in range(phnum):
        _, p_flags, _, _, _, p_filesz, _ = pil_squash.parse_phdr(
            mdt_data, phoff + i * phentsize, is_64
        )
        if p_filesz == 0:
            continue
        seg_type = (p_flags >> 24) & 7
        if seg_type == pil_squash.QCOM_SEG_HASH and hash_offset + p_filesz <= len(mdt_data):
            hash_offset += p_filesz
            continue
        bxx = os.path.join(subsys_dir, f"{prefix}.b{i:02d}")
        if not os.path.isfile(bxx) or os.path.getsize(bxx) < p_filesz:
            missing.append(f"{prefix}.b{i:02d}")

    return len(missing) == 0, missing


def extract_subsystems_from_non_hlos(
    non_hlos_path: str,
    fw_dir: str,
    targets: Tuple[str, ...] = ("cdsp", "venus", "slpi", "npu", "spss"),
) -> Dict[str, List[str]]:
    """Extract split PIL firmware and .jsn files for requested subsystems from NON-HLOS.bin."""
    results: Dict[str, List[str]] = {t: [] for t in targets}
    dir_map = {
        "cdsp": os.path.join(fw_dir, "cdsp"),
        "venus": os.path.join(fw_dir, "video"),
        "slpi": os.path.join(fw_dir, "slpi"),
        "npu": os.path.join(fw_dir, "npu"),
        "spss": os.path.join(fw_dir, "spss"),
    }
    patterns = {
        t: re.compile(rf"^{re.escape(t)}(?:[a-z0-9_]*)\.(?:mdt|b\d+|jsn|mbn|elf|sig)$", re.IGNORECASE)
        for t in targets
    }

    with audio_prep.FatVolume(non_hlos_path) as fat:
        print(
            f"Opened {non_hlos_path}: FAT{fat.fat_type}, "
            f"bps={fat.bps}, spc={fat.spc}, clusters={fat.cnt_clus}"
        )
        entries = fat.list_files()
        has_image_dir = any(
            rel.replace("\\", "/").lower().startswith("image/") for rel, _, _ in entries
        )

        for rel, clus, size in sorted(entries, key=lambda x: x[0].lower()):
            rel_norm = rel.replace("\\", "/").lower()
            if has_image_dir:
                if not rel_norm.startswith("image/") or rel_norm.count("/") != 1:
                    continue
            elif "/" in rel_norm and not rel_norm.startswith("image/"):
                continue

            base = os.path.basename(rel)
            base_lower = base.lower()
            matched_target: Optional[str] = None
            for t in targets:
                if patterns[t].match(base_lower):
                    matched_target = t
                    break
            if matched_target is None:
                continue

            dst_dir = dir_map[matched_target]
            os.makedirs(dst_dir, exist_ok=True)
            data = fat.read_chain(clus, size)
            dst_path = os.path.join(dst_dir, base_lower)
            with open(dst_path, "wb") as out_f:
                out_f.write(data)
            results[matched_target].append(base_lower)

    return results


def ensure_subsystem_firmware(
    woa_root: str,
    fw_dir: str,
    non_hlos_arg: Optional[str],
    rom_tgz_arg: Optional[str],
    force_extract: bool,
) -> Dict[str, str]:
    """Ensure CDSP and Venus split firmware exist in fw_dir, extracting from NON-HLOS if needed."""
    if non_hlos_arg and rom_tgz_arg:
        raise ValueError("Pass either --non-hlos or --rom-tgz, not both")

    cdsp_dir = os.path.join(fw_dir, "cdsp")
    video_dir = os.path.join(fw_dir, "video")
    slpi_dir = os.path.join(fw_dir, "slpi")
    npu_dir = os.path.join(fw_dir, "npu")
    spss_dir = os.path.join(fw_dir, "spss")

    cdsp_ok, _ = validate_split_dir(cdsp_dir, "cdsp")
    venus_ok, _ = validate_split_dir(video_dir, "venus")

    need_extract = force_extract or bool(non_hlos_arg) or bool(rom_tgz_arg) or not (cdsp_ok and venus_ok)
    if not need_extract:
        print(f"Using existing CDSP ({cdsp_dir}) and Venus ({video_dir}) split firmware")
    else:
        if non_hlos_arg:
            non_hlos_path = resolve_path(woa_root, non_hlos_arg)
            rom_tgz_path = None
        elif rom_tgz_arg:
            non_hlos_path = None
            rom_tgz_path = resolve_path(woa_root, rom_tgz_arg)
        else:
            non_hlos_path, rom_tgz_path = audio_prep.discover_firmware_source(woa_root)

        extract_targets = ("cdsp", "venus", "slpi", "npu", "spss")
        if non_hlos_path is not None:
            if not os.path.isfile(non_hlos_path):
                raise FileNotFoundError(f"NON-HLOS.bin not found: {non_hlos_path}")
            extracted = extract_subsystems_from_non_hlos(non_hlos_path, fw_dir, extract_targets)
        else:
            assert rom_tgz_path is not None
            with tempfile.TemporaryDirectory(prefix="pipa_cdsp_non_hlos_") as tmpdir:
                tmp_non_hlos = os.path.join(tmpdir, "NON-HLOS.bin")
                audio_prep.extract_non_hlos_from_tgz(rom_tgz_path, tmp_non_hlos)
                extracted = extract_subsystems_from_non_hlos(tmp_non_hlos, fw_dir, extract_targets)

        for name, files in extracted.items():
            if files:
                print(f"Extracted {len(files)} {name.upper()} firmware files from NON-HLOS.bin")
            else:
                print(f"Note: no {name.upper()} firmware files found in NON-HLOS.bin")

    cdsp_ok, cdsp_missing = validate_split_dir(cdsp_dir, "cdsp")
    if not cdsp_ok:
        raise RuntimeError(f"Incomplete CDSP firmware in {cdsp_dir}: {', '.join(cdsp_missing)}")
    venus_ok, venus_missing = validate_split_dir(video_dir, "venus")
    if not venus_ok:
        raise RuntimeError(f"Incomplete Venus firmware in {video_dir}: {', '.join(venus_missing)}")

    return {
        "cdsp": cdsp_dir,
        "video": video_dir,
        "slpi": slpi_dir,
        "npu": npu_dir,
        "spss": spss_dir,
    }


def backup_kona_originals(kona_root: str, orig_backup_dir: str) -> Dict[str, str]:
    """Back up original Kona CDSP/Venus/SLPI payloads without overwriting existing backups."""
    os.makedirs(orig_backup_dir, exist_ok=True)
    hashes: Dict[str, str] = {}

    cdsp_src = os.path.join(kona_root, "Extensions", "Subsystems", "Compute")
    dxkm_src = os.path.join(kona_root, "Drivers", "Graphics", "DXKM")
    slpi_src = os.path.join(kona_root, "Extensions", "Subsystems", "Sensors")

    required_files = [
        ("qccdsp8250.mbn", os.path.join(cdsp_src, "qccdsp8250.mbn")),
        ("qcsubsys_ext_cdsp8250.cat", os.path.join(cdsp_src, "qcsubsys_ext_cdsp8250.cat")),
        ("qcvss8250.mbn", os.path.join(dxkm_src, "qcvss8250.mbn")),
    ]
    for name, src_path in required_files:
        if not os.path.isfile(src_path):
            raise FileNotFoundError(f"Missing original Kona file: {src_path}")
        dst_path = os.path.join(orig_backup_dir, name)
        if not os.path.exists(dst_path):
            shutil.copy2(src_path, dst_path)
        hashes[name] = sha256_file(dst_path)

    cdsp_sub = os.path.join(cdsp_src, "CDSP")
    if os.path.isdir(cdsp_sub):
        copy_missing_tree(cdsp_sub, os.path.join(orig_backup_dir, "CDSP"))

    slpi_mbn = os.path.join(slpi_src, "qcslpi8250.mbn")
    slpi_cat = os.path.join(slpi_src, "qcsubsys_ext_scss8250.cat")
    if os.path.isfile(slpi_mbn):
        dst_slpi = os.path.join(orig_backup_dir, "qcslpi8250.mbn")
        if not os.path.exists(dst_slpi):
            shutil.copy2(slpi_mbn, dst_slpi)
        hashes["qcslpi8250.mbn"] = sha256_file(dst_slpi)
    if os.path.isfile(slpi_cat):
        dst_cat = os.path.join(orig_backup_dir, "qcsubsys_ext_scss8250.cat")
        if not os.path.exists(dst_cat):
            shutil.copy2(slpi_cat, dst_cat)

    print(
        f"Kona original backups ready in {orig_backup_dir} "
        f"(qccdsp8250.mbn={hashes['qccdsp8250.mbn'][:16]}..., "
        f"qcvss8250.mbn={hashes['qcvss8250.mbn'][:16]}...)"
    )
    return hashes


def stage_cdsp_video_pipa(
    fw_dirs: Dict[str, str],
    kona_root: str,
    out_dir: str,
    orig_hashes: Dict[str, str],
) -> Tuple[str, Dict[str, object]]:
    """Stage CDSP extension, Venus firmware, optional SLPI/NPU firmware, and Kona SoC drivers."""
    stage_root = os.path.join(out_dir, "cdsp_video_pipa")
    os.makedirs(stage_root, exist_ok=True)

    manifest: Dict[str, object] = {
        "device": "Xiaomi Pad 6 (pipa / SM8250-AC)",
        "stage_root": stage_root,
        "firmware": {},
        "soc_drivers": [],
        "dxkm_video_mfts": [],
    }
    fw_manifest: Dict[str, object] = manifest["firmware"]  # type: ignore[assignment]

    # 1. Stage CDSP Extension (Extensions/Subsystems/Compute) with Xiaomi-signed qccdsp8250.mbn
    cdsp_src = os.path.join(kona_root, "Extensions", "Subsystems", "Compute")
    if not os.path.isfile(os.path.join(cdsp_src, "qcsubsys_ext_cdsp8250.inf")):
        raise FileNotFoundError(f"Missing qcsubsys_ext_cdsp8250.inf in {cdsp_src}")
    cdsp_dst = os.path.join(stage_root, "cdsp_ext")
    copied = copy_dir_files(cdsp_src, cdsp_dst)
    print(f"Staged {copied} entries from {cdsp_src} -> {cdsp_dst}")

    cdsp_mdt = os.path.join(fw_dirs["cdsp"], "cdsp.mdt")
    out_cdsp_mbn = os.path.join(cdsp_dst, "qccdsp8250.mbn")
    pil_squash.squash(cdsp_mdt, out_cdsp_mbn)
    pil_squash.validate_elf(out_cdsp_mbn)
    cdsp_info = inspect_elf_load_range(out_cdsp_mbn)
    if cdsp_info["sha256"] == orig_hashes["qccdsp8250.mbn"]:
        raise RuntimeError("qccdsp8250.mbn still matches original Kona hash after squash")
    cdsp_info["kona_orig_sha256"] = orig_hashes["qccdsp8250.mbn"]
    cdsp_info["staged_path"] = out_cdsp_mbn
    fw_manifest["cdsp"] = cdsp_info
    print(
        f"Verified Xiaomi qccdsp8250.mbn: ELF{cdsp_info['elf_bits']}, "
        f"paddr={cdsp_info['min_paddr']}..{cdsp_info['max_paddr_end']}, "
        f"sha256={cdsp_info['sha256']}"
    )

    # 2. Squash Xiaomi Venus firmware (venus.mdt -> venus_fw/qcvss8250.mbn)
    venus_mdt = os.path.join(fw_dirs["video"], "venus.mdt")
    venus_dst_dir = os.path.join(stage_root, "venus_fw")
    os.makedirs(venus_dst_dir, exist_ok=True)
    out_venus_mbn = os.path.join(venus_dst_dir, "qcvss8250.mbn")
    pil_squash.squash(venus_mdt, out_venus_mbn)
    pil_squash.validate_elf(out_venus_mbn)
    venus_info = inspect_elf_load_range(out_venus_mbn)
    if venus_info["sha256"] == orig_hashes["qcvss8250.mbn"]:
        raise RuntimeError("qcvss8250.mbn still matches original Kona hash after squash")
    venus_info["kona_orig_sha256"] = orig_hashes["qcvss8250.mbn"]
    venus_info["staged_path"] = out_venus_mbn
    fw_manifest["venus"] = venus_info
    print(
        f"Verified Xiaomi qcvss8250.mbn: ELF{venus_info['elf_bits']}, "
        f"paddr={venus_info['min_paddr']}..{venus_info['max_paddr_end']}, "
        f"sha256={venus_info['sha256']}"
    )

    # Record DXKM hardware video MFT DLLs present in Kona BSP
    dxkm_src = os.path.join(kona_root, "Drivers", "Graphics", "DXKM")
    if os.path.isdir(dxkm_src):
        mfts = sorted(
            n for n in os.listdir(dxkm_src)
            if n.lower().startswith(DXKM_VIDEO_MFT_PREFIX) and n.lower().endswith(".dll")
        )
        manifest["dxkm_video_mfts"] = mfts
        print(f"Found {len(mfts)} Venus hardware video MFT DLLs in Kona DXKM")

    # 3. Optional SLPI (Sensors DSP) if slpi.mdt is present
    slpi_ok, _ = validate_split_dir(fw_dirs["slpi"], "slpi")
    slpi_src = os.path.join(kona_root, "Extensions", "Subsystems", "Sensors")
    if slpi_ok and os.path.isfile(os.path.join(slpi_src, "qcsubsys_ext_scss8250.inf")):
        slpi_dst = os.path.join(stage_root, "slpi_ext")
        copy_dir_files(slpi_src, slpi_dst)
        out_slpi_mbn = os.path.join(slpi_dst, "qcslpi8250.mbn")
        pil_squash.squash(os.path.join(fw_dirs["slpi"], "slpi.mdt"), out_slpi_mbn)
        pil_squash.validate_elf(out_slpi_mbn)
        slpi_info = inspect_elf_load_range(out_slpi_mbn)
        slpi_info["kona_orig_sha256"] = orig_hashes.get("qcslpi8250.mbn")
        slpi_info["staged_path"] = out_slpi_mbn
        fw_manifest["slpi"] = slpi_info
        print(
            f"Verified Xiaomi qcslpi8250.mbn: ELF{slpi_info['elf_bits']}, "
            f"paddr={slpi_info['min_paddr']}..{slpi_info['max_paddr_end']}"
        )

    # 4. Optional NPU firmware if npu.mdt is present
    npu_ok, _ = validate_split_dir(fw_dirs["npu"], "npu")
    if npu_ok:
        npu_dst_dir = os.path.join(stage_root, "npu_fw")
        os.makedirs(npu_dst_dir, exist_ok=True)
        out_npu_mbn = os.path.join(npu_dst_dir, "qcnpu8250.mbn")
        pil_squash.squash(os.path.join(fw_dirs["npu"], "npu.mdt"), out_npu_mbn)
        pil_squash.validate_elf(out_npu_mbn)
        npu_info = inspect_elf_load_range(out_npu_mbn)
        npu_info["staged_path"] = out_npu_mbn
        fw_manifest["npu"] = npu_info
        print(f"Verified Xiaomi qcnpu8250.mbn: paddr={npu_info['min_paddr']}..{npu_info['max_paddr_end']}")

    # 5. Optional SPSS files inventory (note: retail pipa SPSS uses Xiaomi-signed blobs if present)
    if os.path.isdir(fw_dirs["spss"]) and os.listdir(fw_dirs["spss"]):
        fw_manifest["spss_files"] = sorted(os.listdir(fw_dirs["spss"]))

    # 6. Stage unmodified Qualcomm-signed Kona BSP SoC / FastRPC / Crypto / Thermal drivers
    drivers_root = os.path.join(kona_root, "Drivers")
    soc_dst_root = os.path.join(stage_root, "soc_drivers")
    os.makedirs(soc_dst_root, exist_ok=True)
    soc_list: List[Dict[str, object]] = manifest["soc_drivers"]  # type: ignore[assignment]

    for rel in SOC_DRIVER_DIRS:
        src_dir = os.path.join(drivers_root, rel)
        if not os.path.isdir(src_dir):
            raise FileNotFoundError(f"Missing Kona SoC driver directory: {src_dir}")
        infs = sorted(n for n in os.listdir(src_dir) if n.lower().endswith(".inf"))
        if not infs:
            raise RuntimeError(f"No .inf found in Kona driver directory: {src_dir}")
        dst_dir = os.path.join(soc_dst_root, rel)
        n_files = copy_dir_files(src_dir, dst_dir)
        soc_list.append({"rel_dir": rel, "infs": infs, "entries": n_files})
        print(f"Staged SoC driver {rel} ({n_files} entries, INFs={infs})")

    # 7. Write safe PIL/PEP registry helper, Windows re-signing script, and manifest.json
    reg_path = os.path.join(stage_root, "pipa_pil_soc_safe.reg")
    with open(reg_path, "wb") as f:
        f.write(PIPA_PIL_SOC_SAFE_REG.encode("ascii"))

    resign_path = os.path.join(stage_root, "resign_cdsp_video_win.ps1")
    with open(resign_path, "wb") as f:
        f.write(RESIGN_CDSP_VIDEO_WIN_PS1.replace("\n", "\r\n").encode("ascii"))

    manifest_path = os.path.join(stage_root, "manifest.json")
    with open(manifest_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")

    print(f"Generated {reg_path}")
    print(f"Generated {resign_path}")
    print(f"Generated {manifest_path}")
    return stage_root, manifest


def verify_staged_outputs(
    stage_root: str,
    orig_backup_dir: str,
    orig_hashes: Dict[str, str],
) -> None:
    required = (
        os.path.join("cdsp_ext", "qcsubsys_ext_cdsp8250.inf"),
        os.path.join("cdsp_ext", "qcsubsys_ext_cdsp8250.cat"),
        os.path.join("cdsp_ext", "qccdsp8250.mbn"),
        os.path.join("cdsp_ext", "RCDS.bin"),
        os.path.join("venus_fw", "qcvss8250.mbn"),
        "pipa_pil_soc_safe.reg",
        "resign_cdsp_video_win.ps1",
        "manifest.json",
    )
    for rel in required:
        p = os.path.join(stage_root, rel)
        if not os.path.isfile(p) or os.path.getsize(p) == 0:
            raise RuntimeError(f"Staged file missing or empty: {p}")

    cdsp_sub = os.path.join(stage_root, "cdsp_ext", "CDSP")
    if not os.path.isdir(cdsp_sub) or not os.path.isfile(os.path.join(cdsp_sub, "fastrpc_shell_3")):
        raise RuntimeError(f"Staged CDSP FastRPC shell directory incomplete: {cdsp_sub}")

    cdsp_mbn = os.path.join(stage_root, "cdsp_ext", "qccdsp8250.mbn")
    venus_mbn = os.path.join(stage_root, "venus_fw", "qcvss8250.mbn")
    pil_squash.validate_elf(cdsp_mbn)
    pil_squash.validate_elf(venus_mbn)
    if sha256_file(cdsp_mbn) == orig_hashes["qccdsp8250.mbn"]:
        raise RuntimeError("Staged qccdsp8250.mbn still matches Kona original hash")
    if sha256_file(venus_mbn) == orig_hashes["qcvss8250.mbn"]:
        raise RuntimeError("Staged qcvss8250.mbn still matches Kona original hash")

    for rel in SOC_DRIVER_DIRS:
        d = os.path.join(stage_root, "soc_drivers", rel)
        if not os.path.isdir(d):
            raise RuntimeError(f"Staged SoC driver dir missing: {d}")
        files = os.listdir(d)
        if not any(f.lower().endswith(".inf") for f in files):
            raise RuntimeError(f"No .inf in staged SoC driver dir: {d}")

    for backup_name in ("qccdsp8250.mbn", "qcsubsys_ext_cdsp8250.cat", "qcvss8250.mbn"):
        bp = os.path.join(orig_backup_dir, backup_name)
        if not os.path.isfile(bp) or os.path.getsize(bp) == 0:
            raise RuntimeError(f"Kona backup file missing or empty: {bp}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--woa-root",
        default=DEFAULT_WOA_ROOT,
        help=f"Workspace root containing pipa_firmware, kona_bsp, and staged_drivers (default: {DEFAULT_WOA_ROOT})",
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
    ap.add_argument(
        "--non-hlos",
        default=None,
        help="Path to NON-HLOS.bin to extract CDSP/Venus/SLPI/NPU/SPSS split firmware from",
    )
    ap.add_argument(
        "--rom-tgz",
        default=None,
        help="Path to stock pipa fastboot .tgz archive containing images/NON-HLOS.bin",
    )
    ap.add_argument(
        "--force-extract",
        action="store_true",
        help="Re-extract subsystem split firmware from NON-HLOS.bin even if already present",
    )
    args = ap.parse_args()

    woa_root = os.path.abspath(args.woa_root)
    fw_dir = resolve_path(woa_root, args.fw_dir)
    kona_root = resolve_path(woa_root, args.kona_root)
    out_dir = resolve_path(woa_root, args.out_dir)

    fw_dirs = ensure_subsystem_firmware(
        woa_root=woa_root,
        fw_dir=fw_dir,
        non_hlos_arg=args.non_hlos,
        rom_tgz_arg=args.rom_tgz,
        force_extract=args.force_extract,
    )
    orig_backup_dir = os.path.join(out_dir, "kona_orig_mbn")
    orig_hashes = backup_kona_originals(kona_root, orig_backup_dir)
    stage_root, manifest = stage_cdsp_video_pipa(fw_dirs, kona_root, out_dir, orig_hashes)
    verify_staged_outputs(stage_root, orig_backup_dir, orig_hashes)

    print("\nStaging complete and verified:")
    print(f"  Stage root : {stage_root}")
    print(f"  CDSP ext   : {os.path.join(stage_root, 'cdsp_ext')}")
    print(f"  Venus FW   : {os.path.join(stage_root, 'venus_fw', 'qcvss8250.mbn')}")
    print(f"  SoC drivers: {os.path.join(stage_root, 'soc_drivers')} ({len(SOC_DRIVER_DIRS)} packages)")
    print(f"  Kona backup: {orig_backup_dir}")
    print(
        "  IMPORTANT  : Run resign_cdsp_video_win.ps1 on Windows with WDK before installing "
        "qcsubsys_ext_cdsp8250.inf (and pass -SyncVenusToQcdx to update qcdx8250_pipa)."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

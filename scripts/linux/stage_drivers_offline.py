#!/usr/bin/env python3
"""Offline Linux driver, firmware, unattend.xml, and registry stager for woa-pipa.

Prepares a mounted (or target) Windows 11 ARM64 partition on Xiaomi Pad 6 (pipa)
from Linux without bundling proprietary binaries into the woa-pipa repository.

Defaults to --dry-run (read-only preview). Pass --apply or --execute to write
files to the target Windows root.
"""

import sys

sys.dont_write_bytecode = True

import argparse
import datetime
import os
import shutil
import subprocess
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_UNATTEND = REPO_ROOT / "scripts" / "windows" / "unattend.xml"
DEFAULT_BATCH_BASE = REPO_ROOT / "scripts" / "windows" / "batch_base.txt"
DEFAULT_BATCH_GPU_DEPS = REPO_ROOT / "scripts" / "windows" / "batch_gpu_deps.txt"
DEFAULT_BATCH_TYPEC_BATTERY = REPO_ROOT / "scripts" / "windows" / "batch_typec_battery.txt"
DEFAULT_BATCH_AUDIO = REPO_ROOT / "scripts" / "windows" / "batch_audio.txt"

# Files/drivers known to break or hang pipa if injected offline
UNSAFE_FILENAME_BLOCKLIST = {
    "ppmsettings-8250profiles.wd.ppkg",
}
UNSAFE_DIR_HINTS = (
    "qcspi8250",
    "qcwlan8250",
    "qcuart8250",
    "qcbtfmuart8250",
)
KONA_BATTERY_DUPLICATE_INFS = (
    "qcbattmngr8250.inf",
    "qcbattminiclass8250.inf",
)

UNATTEND_NS = "urn:schemas-microsoft-com:unattend"
WCM_NS = "http://schemas.microsoft.com/WMIConfig/2002/State"
ET.register_namespace("", UNATTEND_NS)
ET.register_namespace("wcm", WCM_NS)


def _u(tag: str) -> str:
    return f"{{{UNATTEND_NS}}}{tag}"


def _wcm(attr: str) -> str:
    return f"{{{WCM_NS}}}{attr}"


def parse_batch_file(batch_path: Path) -> List[str]:
    entries: List[str] = []
    for raw in batch_path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        entries.append(line.replace("\\", "/"))
    return entries


def contains_inf(directory: Path) -> bool:
    if not directory.is_dir():
        return False
    for _, _, files in os.walk(directory):
        if any(f.lower().endswith(".inf") for f in files):
            return True
    return False


def resolve_kona_paths(
    kona_drivers: Optional[Path],
    kona_root: Optional[Path],
) -> Tuple[Optional[Path], Optional[Path]]:
    """Resolve both kona_bsp root and kona_bsp/Drivers from either flag."""
    drv = kona_drivers
    root = kona_root
    if root and not drv:
        cand = root / "Drivers"
        if cand.is_dir():
            drv = cand
    if drv and not root:
        if drv.name.lower() == "drivers" and (drv.parent / "Drivers").is_dir():
            root = drv.parent
        elif (drv / "Drivers").is_dir():
            root = drv
            drv = drv / "Drivers"
        else:
            root = drv.parent
    return drv, root


def inspect_wifi_driver_dir(wifi_dir: Path) -> Tuple[bool, List[str]]:
    """Validate a candidate QCA6390 (PCI\\VEN_17CB&DEV_1101) ARM64 driver directory."""
    warnings: List[str] = []
    infs: List[Path] = []
    for root, _, files in os.walk(wifi_dir):
        for fname in sorted(files):
            if fname.lower().endswith(".inf"):
                infs.append(Path(root) / fname)

    if not infs:
        warnings.append(f"Wi-Fi driver directory has no .inf files: {wifi_dir}")
        return False, warnings

    has_17cb_1101 = False
    has_17cb = False
    has_arm64 = False
    has_amd64 = False

    for inf_path in infs:
        if "qcwlan8250" in inf_path.name.lower():
            warnings.append(f"Skipping unsafe Wi-Fi driver ({inf_path}): qcwlan8250 is SNOC WCN399x, not pipa QCA6390")
            return False, warnings
        raw = inf_path.read_bytes()
        if raw.startswith((b"\xff\xfe", b"\xfe\xff")) or b"\x00" in raw[:128]:
            text = raw.decode("utf-16", errors="ignore")
        else:
            text = raw.decode("utf-8", errors="ignore")
        upper = text.upper()
        if "QCWLAN8250" in upper:
            warnings.append(f"Skipping unsafe Wi-Fi driver ({inf_path}): references qcwlan8250 (SNOC WCN399x)")
            return False, warnings
        if "VEN_17CB&DEV_1101" in upper:
            has_17cb_1101 = True
        if "VEN_17CB" in upper:
            has_17cb = True
        if "NTARM64" in upper:
            has_arm64 = True
        if "NTAMD64" in upper:
            has_amd64 = True

    if not has_arm64:
        if has_amd64:
            warnings.append(f"Refusing AMD64-only Wi-Fi driver package ({wifi_dir}): no NTARM64 section in .inf")
            return False, warnings
        warnings.append(f"Wi-Fi INF(s) under {wifi_dir} do not explicitly declare NTARM64; verify ARM64 architecture")

    if not has_17cb_1101:
        if has_17cb:
            warnings.append(f"Wi-Fi INF(s) under {wifi_dir} reference VEN_17CB without DEV_1101 (QCA6390); verify HWID match")
        else:
            warnings.append(f"Wi-Fi INF(s) under {wifi_dir} do not mention VEN_17CB; verify this package targets QCA6390")

    return True, warnings


def discover_driver_sources(
    artifacts_dir: Optional[Path],
    staged_dir: Optional[Path],
    kona_drivers: Optional[Path],
    batches: List[Path],
    extra_dirs: List[Path],
    gpu_stage: str,
    kona_root: Optional[Path] = None,
    typec_battery: bool = False,
    battery_driver: str = "pipafg",
    wifi: bool = False,
    wifi_driver_dir: Optional[Path] = None,
    audio: bool = False,
    hall: bool = False,
    cdsp: bool = False,
    include_slpi: bool = False,
    include_spss: bool = False,
) -> Tuple[List[Tuple[str, Path]], List[str]]:
    """Collect (target_rel_subdir, source_dir) pairs and warnings."""
    packages: List[Tuple[str, Path]] = []
    warnings: List[str] = []

    if typec_battery and battery_driver == "both":
        warnings.append(
            "--battery-driver both stages both pipafg and Kona qcbattmngr/qcbattminiclass; "
            "Windows may report two battery devices"
        )

    # 1. CI-built ARM64 driver packages (pipa-drivers-arm64)
    if artifacts_dir:
        base = artifacts_dir / "pipa-drivers-arm64" if (artifacts_dir / "pipa-drivers-arm64").is_dir() else artifacts_dir
        ci_required = ["qcpep8250", "ktz8866", "nt36532spi", "pipapwr"]
        if typec_battery:
            ci_required.extend(["pipausbc", "pipabatt"])
        for idx, name in enumerate(ci_required, start=1):
            cand = base / name
            if cand.is_dir() and contains_inf(cand):
                packages.append((f"{idx:02d}_ci_{name}", cand))
            else:
                warnings.append(f"CI driver package not found or missing .inf: {cand}")
        if typec_battery and battery_driver in ("pipafg", "both"):
            pipafg_cand = base / "pipafg"
            if pipafg_cand.is_dir() and contains_inf(pipafg_cand):
                packages.append(("07_ci_pipafg", pipafg_cand))
        if audio:
            pipaamp_cand = base / "pipaamp"
            if pipaamp_cand.is_dir() and contains_inf(pipaamp_cand):
                packages.append(("08_ci_pipaamp", pipaamp_cand))
            else:
                warnings.append(f"CI driver package not found or missing .inf: {pipaamp_cand}")
        pipabt_cand = base / "pipabt"
        if pipabt_cand.is_dir() and contains_inf(pipabt_cand):
            packages.append(("09_ci_pipabt", pipabt_cand))
        if hall:
            pipahall_cand = base / "pipahall"
            if pipahall_cand.is_dir() and contains_inf(pipahall_cand):
                packages.append(("09b_ci_pipahall", pipahall_cand))
            else:
                warnings.append(f"CI driver package not found or missing .inf: {pipahall_cand}")

    # 2. Kona BSP batch packages (e.g., batch_base.txt)
    if kona_drivers:
        if not kona_drivers.is_dir():
            warnings.append(f"--kona-drivers directory does not exist: {kona_drivers}")
        else:
            for bpath in batches:
                if not bpath.is_file():
                    warnings.append(f"Batch file not found: {bpath}")
                    continue
                for rel in parse_batch_file(bpath):
                    src = kona_drivers / rel
                    if src.is_dir() and contains_inf(src):
                        packages.append((f"10_kona/{rel}", src))
                    else:
                        warnings.append(f"Batch entry missing or lacks .inf: {src}")

    # 2b. Type-C & Battery Kona BSP INFs (batch_typec_battery.txt, relative to kona_bsp/)
    if typec_battery:
        if not DEFAULT_BATCH_TYPEC_BATTERY.is_file():
            warnings.append(f"Type-C/Battery batch file not found: {DEFAULT_BATCH_TYPEC_BATTERY}")
        elif not kona_root and not kona_drivers:
            warnings.append("--typec-battery requested without --kona-drivers/--kona-root; skipping Kona Type-C/Battery INFs")
        else:
            base_root = kona_root if (kona_root and kona_root.is_dir()) else kona_drivers
            for rel in parse_batch_file(DEFAULT_BATCH_TYPEC_BATTERY):
                rel_p = Path(rel)
                if battery_driver == "pipafg" and rel_p.name.lower() in KONA_BATTERY_DUPLICATE_INFS:
                    continue
                cand = (base_root / rel_p) if base_root else rel_p
                if not cand.exists() and kona_drivers and (kona_drivers / rel_p).exists():
                    cand = kona_drivers / rel_p
                src_dir = cand.parent if cand.suffix.lower() == ".inf" else cand
                valid = cand.is_file() if cand.suffix.lower() == ".inf" else cand.is_dir()
                if valid and contains_inf(src_dir):
                    try:
                        rel_dir = src_dir.relative_to(base_root)
                    except ValueError:
                        rel_dir = Path(src_dir.name)
                    packages.append((f"15_typec_battery/{rel_dir.as_posix()}", src_dir))
                else:
                    warnings.append(f"Type-C/Battery Kona entry missing: {cand}")

    # 2c. Audio Kona BSP INFs (batch_audio.txt, relative to kona_bsp/)
    if audio:
        if not DEFAULT_BATCH_AUDIO.is_file():
            warnings.append(f"Audio batch file not found: {DEFAULT_BATCH_AUDIO}")
        elif not kona_root and not kona_drivers:
            warnings.append("--audio requested without --kona-drivers/--kona-root; skipping Kona Audio INFs")
        else:
            base_root = kona_root if (kona_root and kona_root.is_dir()) else kona_drivers
            for rel in parse_batch_file(DEFAULT_BATCH_AUDIO):
                rel_p = Path(rel)
                cand = (base_root / rel_p) if base_root else rel_p
                if not cand.exists() and kona_drivers and (kona_drivers / rel_p).exists():
                    cand = kona_drivers / rel_p
                src_dir = cand.parent if cand.suffix.lower() == ".inf" else cand
                valid = cand.is_file() if cand.suffix.lower() == ".inf" else cand.is_dir()
                if valid and contains_inf(src_dir):
                    try:
                        rel_dir = src_dir.relative_to(base_root)
                    except ValueError:
                        rel_dir = Path(src_dir.name)
                    packages.append((f"18_audio/{rel_dir.as_posix()}", src_dir))
                else:
                    warnings.append(f"Audio Kona entry missing: {cand}")

    # 3. Staged GPU / _DEP / Audio packages (from prepare_pipa_gpu_driver.py / prepare_pipa_audio_driver.py)
    if staged_dir:
        if gpu_stage in ("deps", "gpu"):
            deps_root = staged_dir / "gpu_deps_pipa"
            if deps_root.is_dir():
                if DEFAULT_BATCH_GPU_DEPS.is_file():
                    for rel in parse_batch_file(DEFAULT_BATCH_GPU_DEPS):
                        src = deps_root / rel
                        if src.is_dir() and contains_inf(src):
                            packages.append((f"20_gpu_deps/{rel}", src))
                        else:
                            warnings.append(f"GPU _DEP dir missing: {src}")
                else:
                    packages.append(("20_gpu_deps", deps_root))
            else:
                warnings.append(f"staged gpu_deps_pipa not found under {staged_dir}")
        if audio:
            audio_pipa = staged_dir / "audio_pipa"
            if audio_pipa.is_dir() and contains_inf(audio_pipa):
                packages.append(("25_audio_adsp_pipa", audio_pipa))
            else:
                warnings.append(f"staged audio_pipa not found under {staged_dir}")
        if gpu_stage == "gpu":
            qcdx = staged_dir / "qcdx8250_pipa"
            if qcdx.is_dir() and contains_inf(qcdx):
                packages.append(("30_qcdx8250_pipa", qcdx))
            else:
                warnings.append(f"staged qcdx8250_pipa not found under {staged_dir}")
        if cdsp:
            cdsp_root = staged_dir / "cdsp_video_pipa"
            if cdsp_root.is_dir():
                soc_root = cdsp_root / "soc_drivers"
                if soc_root.is_dir():
                    for inf_path in sorted(soc_root.rglob("*.inf")):
                        if not include_spss and inf_path.name.lower() == "qcsp8250.inf":
                            continue
                        src_dir = inf_path.parent
                        rel_dir = src_dir.relative_to(soc_root).as_posix()
                        packages.append((f"32_cdsp_soc/{rel_dir}", src_dir))
                cdsp_ext = cdsp_root / "cdsp_ext"
                if cdsp_ext.is_dir() and contains_inf(cdsp_ext):
                    packages.append(("33_cdsp_ext_pipa", cdsp_ext))
                else:
                    warnings.append(f"staged cdsp_ext not found under {cdsp_root}")
                if include_slpi:
                    slpi_ext = cdsp_root / "slpi_ext"
                    if slpi_ext.is_dir() and contains_inf(slpi_ext):
                        packages.append(("34_slpi_ext_pipa", slpi_ext))
                    else:
                        warnings.append(f"--include-slpi requested but slpi_ext not found under {cdsp_root}")
            else:
                warnings.append(f"staged cdsp_video_pipa not found under {staged_dir} (run prepare_pipa_cdsp_video_driver.py)")
    else:
        if audio:
            warnings.append("--audio requested without --staged-dir; skipping staged_drivers/audio_pipa")
        if cdsp:
            warnings.append("--cdsp requested without --staged-dir; skipping staged_drivers/cdsp_video_pipa")

    # 3b. QCA6390 ARM64 Wi-Fi driver (explicit --wifi-driver-dir or auto-discovered under staged_dir)
    if wifi or wifi_driver_dir:
        wifi_cand: Optional[Path] = None
        if wifi_driver_dir:
            if wifi_driver_dir.is_dir() and contains_inf(wifi_driver_dir):
                wifi_cand = wifi_driver_dir
            else:
                warnings.append(f"--wifi-driver-dir missing or has no .inf files: {wifi_driver_dir}")
        elif staged_dir:
            for sub in ("qca6390_wifi_arm64", "qca639x_arm64", "wifi_qca6390"):
                cand = staged_dir / sub
                if cand.is_dir() and contains_inf(cand):
                    wifi_cand = cand
                    break

        if wifi_cand is not None:
            wifi_ok, wifi_warns = inspect_wifi_driver_dir(wifi_cand)
            warnings.extend(wifi_warns)
            if wifi_ok:
                packages.append(("35_wifi_qca6390", wifi_cand))
        else:
            warnings.append(
                "No QCA6390 ARM64 Wi-Fi driver found (place WHQL-signed PCI\\VEN_17CB&DEV_1101 ARM64 package under "
                "staged_drivers/qca6390_wifi_arm64 or pass --wifi-driver-dir)"
            )

    # 4. User-supplied extra driver directories (e.g., QCA639x Wi-Fi ARM64)
    for idx, extra in enumerate(extra_dirs, start=1):
        if not extra.is_dir():
            warnings.append(f"Extra driver directory missing: {extra}")
            continue
        if not contains_inf(extra):
            warnings.append(f"Extra driver directory has no .inf files: {extra}")
            continue
        packages.append((f"40_extra_{idx:02d}_{extra.name}", extra))

    # Deduplicate by resolved source path while preserving order
    seen_src = set()
    deduped: List[Tuple[str, Path]] = []
    for rel, src in packages:
        rsrc = str(src.resolve())
        if rsrc in seen_src:
            continue
        seen_src.add(rsrc)
        lowered = rsrc.lower()
        if any(bad in lowered for bad in UNSAFE_DIR_HINTS):
            warnings.append(f"Skipping unsafe Kona driver directory ({src}): incompatible with pipa hardware")
            continue
        deduped.append((rel, src))

    return deduped, warnings


def discover_firmware_files(
    firmware_dir: Optional[Path],
    touch_fw_dir: Optional[Path],
    bt_fw_dir: Optional[Path],
    artifacts_dir: Optional[Path] = None,
    staged_dir: Optional[Path] = None,
    use_pipagpu: bool = False,
    audio: bool = False,
) -> Tuple[List[Tuple[Path, str]], List[str]]:
    """Find touch, Bluetooth, GPU helper/zap, and audio amp tuning firmware expected under Windows\\System32\\drivers."""
    found: List[Tuple[Path, str]] = []
    warnings: List[str] = []

    touch_dirs: List[Path] = []
    bt_dirs: List[Path] = []
    if touch_fw_dir:
        touch_dirs.append(touch_fw_dir)
    if bt_fw_dir:
        bt_dirs.append(bt_fw_dir)
    if firmware_dir:
        touch_dirs.append(firmware_dir / "touch")
        touch_dirs.append(firmware_dir)
        bt_dirs.append(firmware_dir / "bt")
        bt_dirs.append(firmware_dir)

    touch_names = ("nt36532_csot.bin", "nt36532_tianma.bin")
    touch_hits: Dict[str, Path] = {}
    for d in touch_dirs:
        if not d.is_dir():
            continue
        for name in touch_names:
            cand = d / name
            if cand.is_file() and name not in touch_hits:
                touch_hits[name] = cand
    for name in touch_names:
        if name in touch_hits:
            found.append((touch_hits[name], name))
        elif touch_dirs:
            warnings.append(f"Touch firmware not present (expected by nt36532spi.sys): {name}")

    bt_names = ("htbtfw20.tlv", "htnv20.bin", "htbtfw10.tlv", "htnv10.bin")
    bt_hits: Dict[str, Path] = {}
    for d in bt_dirs:
        if not d.is_dir():
            continue
        for name in bt_names:
            cand = d / name
            if cand.is_file() and name not in bt_hits:
                bt_hits[name] = cand
    for name in bt_names:
        if name in bt_hits:
            found.append((bt_hits[name], name))
    if bt_dirs and ("htbtfw20.tlv" not in bt_hits or "htnv20.bin" not in bt_hits):
        warnings.append("Missing primary QCA6390 BT firmware (htbtfw20.tlv / htnv20.bin)")

    if use_pipagpu:
        pipagpu_hit: Optional[Path] = None
        if artifacts_dir:
            art_base = artifacts_dir / "pipa-drivers-arm64" if (artifacts_dir / "pipa-drivers-arm64").is_dir() else artifacts_dir
            cand = art_base / "pipagpu" / "pipagpu.sys"
            if cand.is_file():
                pipagpu_hit = cand
        if pipagpu_hit is not None:
            found.append((pipagpu_hit, "pipagpu.sys"))
        else:
            warnings.append("pipagpu.sys not found under --artifacts-dir (expected pipagpu/pipagpu.sys)")

        zap_dirs: List[Path] = []
        if firmware_dir:
            zap_dirs.append(firmware_dir / "gpu")
        if staged_dir:
            zap_dirs.append(staged_dir / "gpu_zap_fw")
        for zname in ("a650_zap.mdt", "a650_zap.b00", "a650_zap.b01", "a650_zap.b02"):
            zhit: Optional[Path] = None
            for zdir in zap_dirs:
                zcand = zdir / zname
                if zcand.is_file():
                    zhit = zcand
                    break
            if zhit is not None:
                found.append((zhit, zname))
            else:
                warnings.append(f"Missing GPU Zap firmware ({zname}) in firmware_dir/gpu or staged_dir/gpu_zap_fw")

    if audio:
        acf_cands: List[Path] = []
        if firmware_dir:
            acf_cands.append(firmware_dir / "misc" / "aw882xx_acf.bin")
            acf_cands.append(firmware_dir / "aw882xx_acf.bin")
        if staged_dir:
            acf_cands.append(staged_dir / "audio_pipa" / "aw882xx_acf.bin")
        acf_hit = next((c for c in acf_cands if c.is_file()), None)
        if acf_hit is not None:
            found.append((acf_hit, "aw882xx_acf.bin"))
        else:
            warnings.append("Missing aw882xx_acf.bin speaker amp tuning firmware (expected in firmware_dir/misc or staged_dir/audio_pipa)")

    return found, warnings


def find_support_files(
    artifacts_dir: Optional[Path],
    staged_dir: Optional[Path],
    cert_cer: Optional[Path],
) -> Tuple[Optional[Path], Optional[Path]]:
    """Locate pipa_test_cert.cer and pipa_panel_gop_handoff.reg if present."""
    cer: Optional[Path] = cert_cer if (cert_cer and cert_cer.is_file()) else None
    if not cer and artifacts_dir:
        for cand in (
            artifacts_dir / "pipa_test_cert.cer",
            artifacts_dir / "pipa-drivers-arm64" / "pipa_test_cert.cer",
        ):
            if cand.is_file():
                cer = cand
                break

    gop_reg: Optional[Path] = None
    if staged_dir:
        cand = staged_dir / "qcdx8250_pipa" / "pipa_panel_gop_handoff.reg"
        if cand.is_file():
            gop_reg = cand
    return cer, gop_reg


USER_TOOL_BINARIES = (
    ("pipa-control", "pipa-control.exe"),
    ("pipa-brightness", "pipa-brightness.exe"),
    ("pipa-audio-sync", "pipa-audio-sync.exe"),
)


def discover_user_tools(
    artifacts_dir: Optional[Path],
) -> Tuple[List[Tuple[str, Path]], List[str]]:
    """Discover ARM64 user-mode tool executables under artifacts_dir/tools/ or artifacts_dir/<tool>/."""
    found: List[Tuple[str, Path]] = []
    warnings: List[str] = []
    if not artifacts_dir:
        return found, warnings

    base = artifacts_dir / "pipa-drivers-arm64" if (artifacts_dir / "pipa-drivers-arm64").is_dir() else artifacts_dir
    for tool_name, exe_name in USER_TOOL_BINARIES:
        cands = (
            base / "tools" / tool_name / exe_name,
            base / "tools" / exe_name,
            base / tool_name / exe_name,
            base / exe_name,
        )
        hit = next((c for c in cands if c.is_file()), None)
        if hit is not None:
            found.append((exe_name, hit))

    if not found:
        warnings.append(
            f"No user-mode ARM64 tools (pipa-control.exe / pipa-brightness.exe / pipa-audio-sync.exe) found under {base}"
        )
    return found, warnings


def _reg_expand_sz_hex(value: str) -> str:
    """Encode a string as UTF-16LE null-terminated REG_EXPAND_SZ hex(2) bytes."""
    raw = (value + "\x00").encode("utf-16-le")
    return "hex(2):" + ",".join(f"{b:02x}" for b in raw)


def build_unattend_xml(
    base_unattend: Path,
    driver_windows_paths: List[str],
    has_cert: bool,
    has_gop_reg: bool,
    display_keep_on: int,
    install_drivers_firstboot: bool,
    password: Optional[str],
    timezone: Optional[str],
    typec_battery: bool = False,
    battery_driver: str = "pipafg",
    usb_typec_keep_on: int = 1,
    enable_fast_charge_pump: int = 0,
    wifi: bool = False,
    pcie_keep_on: int = 1,
    wcn_vote_ldo16a: int = 1,
    use_pipagpu: bool = False,
    force_gx_on: int = 0,
    audio: bool = False,
    audio_keep_on: int = 1,
    tert_tdm_pin_init: int = 1,
    enable_speaker_amp: int = 1,
    cdsp: bool = False,
    enable_cpu_dvfs: int = 1,
    enable_qmp_load_state: int = 1,
    staged_tool_names: Optional[List[str]] = None,
    tools_autostart: bool = False,
) -> str:
    """Build unattend.xml containing offlineServicing DriverPaths + specialize + oobeSystem."""
    if base_unattend.is_file():
        tree = ET.parse(base_unattend)
        root = tree.getroot()
    else:
        root = ET.Element(_u("unattend"))

    # Remove existing offlineServicing section if re-generating cleanly
    for child in list(root):
        if child.tag == _u("settings") and child.attrib.get("pass") == "offlineServicing":
            root.remove(child)

    # Insert offlineServicing pass at top
    offline_settings = ET.Element(_u("settings"), {"pass": "offlineServicing"})
    pnp_comp = ET.SubElement(
        offline_settings,
        _u("component"),
        {
            "name": "Microsoft-Windows-PnpCustomizationsNonWinPE",
            "processorArchitecture": "arm64",
            "publicKeyToken": "31bf3856ad364e35",
            "language": "neutral",
            "versionScope": "nonSxS",
        },
    )
    driver_paths_el = ET.SubElement(pnp_comp, _u("DriverPaths"))
    for idx, win_path in enumerate(driver_windows_paths, start=1):
        pac = ET.SubElement(
            driver_paths_el,
            _u("PathAndCredentials"),
            {_wcm("action"): "add", _wcm("keyValue"): str(idx)},
        )
        p_el = ET.SubElement(pac, _u("Path"))
        p_el.text = win_path
    root.insert(0, offline_settings)

    # Locate or create specialize settings
    spec_settings = None
    oobe_settings = None
    for child in root:
        if child.tag == _u("settings") and child.attrib.get("pass") == "specialize":
            spec_settings = child
        elif child.tag == _u("settings") and child.attrib.get("pass") == "oobeSystem":
            oobe_settings = child

    if spec_settings is None:
        spec_settings = ET.SubElement(root, _u("settings"), {"pass": "specialize"})

    if timezone:
        for comp in spec_settings.findall(_u("component")):
            if comp.attrib.get("name") == "Microsoft-Windows-Shell-Setup":
                tz_el = comp.find(_u("TimeZone"))
                if tz_el is None:
                    tz_el = ET.SubElement(comp, _u("TimeZone"))
                tz_el.text = timezone

    # Ensure specialize RunSynchronous includes CrashControl, GpuDisplayKeepOn, cert trust, and GOP reg
    deploy_comp = None
    for comp in spec_settings.findall(_u("component")):
        if comp.attrib.get("name") == "Microsoft-Windows-Deployment":
            deploy_comp = comp
            break
    if deploy_comp is None:
        deploy_comp = ET.SubElement(
            spec_settings,
            _u("component"),
            {
                "name": "Microsoft-Windows-Deployment",
                "processorArchitecture": "arm64",
                "publicKeyToken": "31bf3856ad364e35",
                "language": "neutral",
                "versionScope": "nonSxS",
            },
        )
    run_sync = deploy_comp.find(_u("RunSynchronous"))
    if run_sync is None:
        run_sync = ET.SubElement(deploy_comp, _u("RunSynchronous"))

    existing_orders = []
    existing_cmds = set()
    for cmd_el in run_sync.findall(_u("RunSynchronousCommand")):
        o_el = cmd_el.find(_u("Order"))
        p_el = cmd_el.find(_u("Path"))
        if o_el is not None and o_el.text and o_el.text.isdigit():
            existing_orders.append(int(o_el.text))
        if p_el is not None and p_el.text:
            existing_cmds.add(p_el.text.strip())
    next_order = (max(existing_orders) + 1) if existing_orders else 1

    extra_sync_cmds = [
        r"reg add HKLM\SYSTEM\CurrentControlSet\Control\USB /v OsDefaultRoleSwitchMode /t REG_DWORD /d 1 /f",
        r"reg add HKLM\SYSTEM\CurrentControlSet\Control\BitLocker /v PreventDeviceEncryption /t REG_DWORD /d 1 /f",
        r"reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v AutoReboot /t REG_DWORD /d 0 /f",
        r"reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v CrashDumpEnabled /t REG_DWORD /d 3 /f",
        r"reg add HKLM\SYSTEM\CurrentControlSet\Control\CrashControl /v DisplayParameters /t REG_DWORD /d 1 /f",
        rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v GpuDisplayKeepOn /t REG_DWORD /d {display_keep_on} /f",
        rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v GpuDisplayKeepOn /t REG_DWORD /d {display_keep_on} /f",
    ]
    if has_cert:
        extra_sync_cmds.append(r"certutil -addstore -f Root C:\pipa-drivers\pipa_test_cert.cer")
        extra_sync_cmds.append(r"certutil -addstore -f TrustedPublisher C:\pipa-drivers\pipa_test_cert.cer")
    if has_gop_reg:
        extra_sync_cmds.append(r"reg import C:\pipa-drivers\pipa_panel_gop_handoff.reg")
    if typec_battery:
        disable_batt_child = 1 if battery_driver == "kona" else 0
        extra_sync_cmds.extend(
            [
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v UsbTypecKeepOn /t REG_DWORD /d {usb_typec_keep_on} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v UsbTypecKeepOn /t REG_DWORD /d {usb_typec_keep_on} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipabatt\Parameters /v EnableFastChargePump /t REG_DWORD /d {enable_fast_charge_pump} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipapwr\Parameters /v DisableBatteryChild /t REG_DWORD /d {disable_batt_child} /f",
            ]
        )
    if wifi:
        extra_sync_cmds.extend(
            [
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v PcieKeepOn /t REG_DWORD /d {pcie_keep_on} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v WcnVoteLdo16a /t REG_DWORD /d {wcn_vote_ldo16a} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v PcieKeepOn /t REG_DWORD /d {pcie_keep_on} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v WcnVoteLdo16a /t REG_DWORD /d {wcn_vote_ldo16a} /f",
            ]
        )
    if use_pipagpu:
        extra_sync_cmds.extend(
            [
                r"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipagpu /v Type /t REG_DWORD /d 1 /f",
                r"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipagpu /v Start /t REG_DWORD /d 0 /f",
                r"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipagpu /v ErrorControl /t REG_DWORD /d 1 /f",
                r"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipagpu /v ImagePath /t REG_EXPAND_SZ /d \SystemRoot\System32\drivers\pipagpu.sys /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipagpu /v ForceGxOn /t REG_DWORD /d {force_gx_on} /f",
            ]
        )
    if audio:
        extra_sync_cmds.extend(
            [
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v AudioKeepOn /t REG_DWORD /d {audio_keep_on} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v TertTdmPinInit /t REG_DWORD /d {tert_tdm_pin_init} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v AudioKeepOn /t REG_DWORD /d {audio_keep_on} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v TertTdmPinInit /t REG_DWORD /d {tert_tdm_pin_init} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\pipaamp\Parameters /v EnableSpeakerAmp /t REG_DWORD /d {enable_speaker_amp} /f",
            ]
        )
    if cdsp:
        extra_sync_cmds.extend(
            [
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v EnableCpuDvfs /t REG_DWORD /d {enable_cpu_dvfs} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep\Parameters /v EnableQmpLoadState /t REG_DWORD /d {enable_qmp_load_state} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v EnableCpuDvfs /t REG_DWORD /d {enable_cpu_dvfs} /f",
                rf"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters /v EnableQmpLoadState /t REG_DWORD /d {enable_qmp_load_state} /f",
                r"reg add HKLM\SYSTEM\CurrentControlSet\Services\qcsubsys\Parameters /v CdspRestartEnabled /t REG_DWORD /d 0 /f",
            ]
        )

    for cmd in extra_sync_cmds:
        if cmd in existing_cmds:
            continue
        el = ET.SubElement(run_sync, _u("RunSynchronousCommand"), {_wcm("action"): "add"})
        o_el = ET.SubElement(el, _u("Order"))
        o_el.text = str(next_order)
        p_el = ET.SubElement(el, _u("Path"))
        p_el.text = cmd
        next_order += 1

    if oobe_settings is not None:
        shell_comp = None
        for comp in oobe_settings.findall(_u("component")):
            if comp.attrib.get("name") == "Microsoft-Windows-Shell-Setup":
                shell_comp = comp
                break
        if shell_comp is not None:
            if password is not None:
                for val_el in shell_comp.findall(f".//{_u('Password')}/{_u('Value')}"):
                    val_el.text = password
            if install_drivers_firstboot and driver_windows_paths:
                flc = shell_comp.find(_u("FirstLogonCommands"))
                if flc is None:
                    flc = ET.SubElement(shell_comp, _u("FirstLogonCommands"))
                fl_orders = []
                fl_cmds = set()
                for sc in flc.findall(_u("SynchronousCommand")):
                    o_el = sc.find(_u("Order"))
                    c_el = sc.find(_u("CommandLine"))
                    if o_el is not None and o_el.text and o_el.text.isdigit():
                        fl_orders.append(int(o_el.text))
                    if c_el is not None and c_el.text:
                        fl_cmds.add(c_el.text.strip())
                fl_next = (max(fl_orders) + 1) if fl_orders else 1
                pnp_cmd = r"cmd /c pnputil /add-driver C:\pipa-drivers\*.inf /subdirs /install > C:\pipa-logs\firstboot-pnputil.txt 2>&1"
                if pnp_cmd not in fl_cmds:
                    sc = ET.SubElement(flc, _u("SynchronousCommand"), {_wcm("action"): "add"})
                    o_el = ET.SubElement(sc, _u("Order"))
                    o_el.text = str(fl_next)
                    c_el = ET.SubElement(sc, _u("CommandLine"))
                    c_el.text = pnp_cmd
                    fl_next += 1
            if tools_autostart and staged_tool_names:
                flc = shell_comp.find(_u("FirstLogonCommands"))
                if flc is None:
                    flc = ET.SubElement(shell_comp, _u("FirstLogonCommands"))
                fl_orders = []
                fl_cmds = set()
                for sc in flc.findall(_u("SynchronousCommand")):
                    o_el = sc.find(_u("Order"))
                    c_el = sc.find(_u("CommandLine"))
                    if o_el is not None and o_el.text and o_el.text.isdigit():
                        fl_orders.append(int(o_el.text))
                    if c_el is not None and c_el.text:
                        fl_cmds.add(c_el.text.strip())
                fl_next = (max(fl_orders) + 1) if fl_orders else 1
                # Prefer unified pipa-control.exe if present; otherwise register individual helpers
                autostart_targets = (
                    ["pipa-control.exe"]
                    if "pipa-control.exe" in staged_tool_names
                    else [n for n in ("pipa-brightness.exe", "pipa-audio-sync.exe") if n in staged_tool_names]
                )
                for exe_name in autostart_targets:
                    task_name = "PipaTool_" + Path(exe_name).stem.replace("-", "_")
                    task_cmd = (
                        f'schtasks /Create /F /RL HIGHEST /SC ONLOGON /TN "{task_name}" '
                        f'/TR "C:\\pipa-tools\\{exe_name}"'
                    )
                    if task_cmd not in fl_cmds:
                        sc = ET.SubElement(flc, _u("SynchronousCommand"), {_wcm("action"): "add"})
                        o_el = ET.SubElement(sc, _u("Order"))
                        o_el.text = str(fl_next)
                        c_el = ET.SubElement(sc, _u("CommandLine"))
                        c_el.text = task_cmd
                        fl_next += 1

    ET.indent(root, space="  ")
    return '<?xml version="1.0" encoding="utf-8"?>\n' + ET.tostring(root, encoding="unicode") + "\n"


def build_offline_reg_files(
    display_keep_on: int,
    has_gpu_logs: bool,
    typec_battery: bool = False,
    battery_driver: str = "pipafg",
    usb_typec_keep_on: int = 1,
    enable_fast_charge_pump: int = 0,
    wifi: bool = False,
    pcie_keep_on: int = 1,
    wcn_vote_ldo16a: int = 1,
    use_pipagpu: bool = False,
    force_gx_on: int = 0,
    audio: bool = False,
    audio_keep_on: int = 1,
    tert_tdm_pin_init: int = 1,
    enable_speaker_amp: int = 1,
    cdsp: bool = False,
    enable_cpu_dvfs: int = 1,
    enable_qmp_load_state: int = 1,
) -> Tuple[str, str]:
    """Generate Windows Registry .reg content for SYSTEM and SOFTWARE hives."""
    sys_lines = [
        "Windows Registry Editor Version 5.00",
        "",
        "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Control\\USB]",
        '"OsDefaultRoleSwitchMode"=dword:00000001',
        "",
        "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Control\\BitLocker]",
        '"PreventDeviceEncryption"=dword:00000001',
        "",
        "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Control\\CrashControl]",
        '"AutoReboot"=dword:00000000',
        '"CrashDumpEnabled"=dword:00000003',
        '"DisplayParameters"=dword:00000001',
        "",
        "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\qcpep\\Parameters]",
        f'"GpuDisplayKeepOn"=dword:{display_keep_on:08x}',
    ]
    if typec_battery:
        sys_lines.append(f'"UsbTypecKeepOn"=dword:{usb_typec_keep_on:08x}')
    if wifi:
        sys_lines.append(f'"PcieKeepOn"=dword:{pcie_keep_on:08x}')
        sys_lines.append(f'"WcnVoteLdo16a"=dword:{wcn_vote_ldo16a:08x}')
    if audio:
        sys_lines.append(f'"AudioKeepOn"=dword:{audio_keep_on:08x}')
        sys_lines.append(f'"TertTdmPinInit"=dword:{tert_tdm_pin_init:08x}')
    if cdsp:
        sys_lines.append(f'"EnableCpuDvfs"=dword:{enable_cpu_dvfs:08x}')
        sys_lines.append(f'"EnableQmpLoadState"=dword:{enable_qmp_load_state:08x}')
    sys_lines.extend(
        [
            "",
            "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\qcpep_8480\\Parameters]",
            f'"GpuDisplayKeepOn"=dword:{display_keep_on:08x}',
        ]
    )
    if typec_battery:
        sys_lines.append(f'"UsbTypecKeepOn"=dword:{usb_typec_keep_on:08x}')
    if wifi:
        sys_lines.append(f'"PcieKeepOn"=dword:{pcie_keep_on:08x}')
        sys_lines.append(f'"WcnVoteLdo16a"=dword:{wcn_vote_ldo16a:08x}')
    if audio:
        sys_lines.append(f'"AudioKeepOn"=dword:{audio_keep_on:08x}')
        sys_lines.append(f'"TertTdmPinInit"=dword:{tert_tdm_pin_init:08x}')
    if cdsp:
        sys_lines.append(f'"EnableCpuDvfs"=dword:{enable_cpu_dvfs:08x}')
        sys_lines.append(f'"EnableQmpLoadState"=dword:{enable_qmp_load_state:08x}')
    if use_pipagpu:
        sys_lines.extend(
            [
                "",
                "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\pipagpu]",
                '"Type"=dword:00000001',
                '"Start"=dword:00000000',
                '"ErrorControl"=dword:00000001',
                f'"ImagePath"={_reg_expand_sz_hex(r"\SystemRoot\System32\drivers\pipagpu.sys")}',
                f'"ForceGxOn"=dword:{force_gx_on:08x}',
            ]
        )
    if typec_battery:
        disable_batt_child = 1 if battery_driver == "kona" else 0
        sys_lines.extend(
            [
                "",
                "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\pipabatt\\Parameters]",
                f'"EnableFastChargePump"=dword:{enable_fast_charge_pump:08x}',
                "",
                "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\pipapwr\\Parameters]",
                f'"DisableBatteryChild"=dword:{disable_batt_child:08x}',
            ]
        )
    if audio:
        sys_lines.extend(
            [
                "",
                "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\pipaamp\\Parameters]",
                f'"EnableSpeakerAmp"=dword:{enable_speaker_amp:08x}',
            ]
        )
    if cdsp:
        sys_lines.extend(
            [
                "",
                "[HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Services\\qcsubsys\\Parameters]",
                '"CdspRestartEnabled"=dword:00000000',
                '"SpssRestartEnabled"=dword:00000000',
            ]
        )
    sys_lines.append("")

    sw_lines = [
        "Windows Registry Editor Version 5.00",
        "",
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE]",
        '"BypassNRO"=dword:00000001',
        "",
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run]",
        '"PipaLogs"="cmd /c C:\\\\pipa-logs\\\\dump.cmd"',
    ]
    if has_gpu_logs:
        sw_lines.append('"PipaGpuLogs"="cmd /c C:\\\\pipa-logs\\\\dump_gpu.cmd"')
    if typec_battery:
        sw_lines.append('"PipaTypecBattLogs"="cmd /c C:\\\\woa_pipa_check\\\\dump_typec_battery.cmd"')
    if wifi:
        sw_lines.append('"PipaWifiLogs"="cmd /c C:\\\\woa_pipa_check\\\\dump_wifi.cmd"')
    if audio:
        sw_lines.append('"PipaAudioLogs"="cmd /c C:\\\\woa_pipa_check\\\\dump_audio.cmd"')
    sw_lines.append("")
    return "\r\n".join(sys_lines), "\r\n".join(sw_lines)


def build_genpass_cleanup_reg(instance_keys: Optional[List[str]] = None) -> str:
    """Build single-header .reg clearing genpass/NULL misbinding on QCOM257D (UCP0) and QCOM250D (TLMM)."""
    targets = instance_keys or [
        "HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ACPI\\QCOM257D\\2&daba3ff&0",
        "HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ACPI\\QCOM250D\\0",
    ]
    lines = ["Windows Registry Editor Version 5.00", ""]
    for key in targets:
        lines.extend(
            [
                f"[{key}]",
                '"Service"=-',
                '"Driver"=-',
                '"Class"=-',
                '"ClassGUID"=-',
                '"Mfg"=-',
                '"DeviceDesc"=-',
                '"ConfigFlags"=dword:00000020',
                "",
            ]
        )
    return "\r\n".join(lines)


def build_dump_typec_battery_cmd() -> str:
    """Build C:\\woa_pipa_check\\dump_typec_battery.cmd content for Windows target."""
    return "\r\n".join(
        [
            "@echo off",
            "if not exist C:\\woa_pipa_check mkdir C:\\woa_pipa_check",
            "echo ===== PIPA TYPE-C & BATTERY DIAGNOSTICS %date% %time% ===== > C:\\woa_pipa_check\\last_run.txt",
            "wmic path Win32_Battery get /format:list > C:\\woa_pipa_check\\win32_battery.txt 2>&1",
            'powershell -NoProfile -Command "Get-CimInstance -ClassName Win32_Battery | Format-List *" >> C:\\woa_pipa_check\\win32_battery.txt 2>&1',
            "powercfg /batteryreport /output C:\\woa_pipa_check\\battery_report.html > C:\\woa_pipa_check\\powercfg_battery.txt 2>&1",
            "pnputil /enum-devices /problem > C:\\woa_pipa_check\\problem_devices.txt 2>&1",
            "pnputil /enum-devices /class Battery /drivers > C:\\woa_pipa_check\\pnp_battery.txt 2>&1",
            "pnputil /enum-devices /class USBDevice /drivers > C:\\woa_pipa_check\\pnp_usbdevice.txt 2>&1",
            "pnputil /enum-devices /class USB /drivers > C:\\woa_pipa_check\\pnp_usb.txt 2>&1",
            "pnputil /enum-devices /class System /drivers > C:\\woa_pipa_check\\pnp_system.txt 2>&1",
            "pnputil /enum-devices /drivers > C:\\woa_pipa_check\\all_drivers.txt 2>&1",
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\FSA04480" /s > C:\\woa_pipa_check\\reg_pipausbc.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\PIPA5169" /s >> C:\\woa_pipa_check\\reg_pipausbc.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\PIPA2597" /s > C:\\woa_pipa_check\\reg_pipabatt.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM257D" /s > C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM250D" /s >> C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM2582" /s >> C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM2531" /s >> C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM252D" /s >> C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM257F" /s >> C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM2597" /s >> C:\\woa_pipa_check\\reg_typec_enum.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\PIPA\\PM8150B_BATT" /s > C:\\woa_pipa_check\\reg_services.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\qcpep_8480\\Parameters" /s >> C:\\woa_pipa_check\\reg_services.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\pipausbc" /s >> C:\\woa_pipa_check\\reg_services.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\pipabatt" /s >> C:\\woa_pipa_check\\reg_services.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\pipafg" /s >> C:\\woa_pipa_check\\reg_services.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\pipapwr" /s >> C:\\woa_pipa_check\\reg_services.txt 2>&1',
            "(for %%S in (qcpep_8480 qci2c qcgpio qcadc qcpmictcc qcusbctcpm qcbattmngr qcbattminiclass qcfgbcl pipausbc pipabatt pipafg pipapwr) do @sc query %%S) > C:\\woa_pipa_check\\services_status.txt 2>&1",
            'wevtutil qe System /q:"*[System[Provider[@Name=\'Microsoft-Windows-Kernel-PnP\'] and (Level=1 or Level=2 or Level=3)]]" /c:50 /f:text > C:\\woa_pipa_check\\kmdf_pnp_events.txt 2>&1',
            'wevtutil qe System /q:"*[System[Provider[@Name=\'Microsoft-Windows-DriverFrameworks-KernelMode\']]]" /c:50 /f:text >> C:\\woa_pipa_check\\kmdf_pnp_events.txt 2>&1',
            "dir /b C:\\Windows\\System32\\LogFiles\\WDF > C:\\woa_pipa_check\\wdf_logs.txt 2>&1",
            "if exist C:\\Windows\\System32\\LogFiles\\WDF\\*.etl copy /y C:\\Windows\\System32\\LogFiles\\WDF\\*.etl C:\\woa_pipa_check\\ >> C:\\woa_pipa_check\\wdf_logs.txt 2>&1",
            "echo %date% %time% >> C:\\woa_pipa_check\\last_run.txt",
            "",
        ]
    )


def build_dump_wifi_cmd() -> str:
    """Build C:\\woa_pipa_check\\dump_wifi.cmd content for Windows target."""
    return "\r\n".join(
        [
            "@echo off",
            "if not exist C:\\woa_pipa_check mkdir C:\\woa_pipa_check",
            "echo ===== PIPA WI-FI / PCIe0 DIAGNOSTICS %date% %time% ===== > C:\\woa_pipa_check\\wifi_last_run.txt",
            "if exist C:\\woa_pipa_check\\read_pcie_status.ps1 powershell -NoProfile -ExecutionPolicy Bypass -File C:\\woa_pipa_check\\read_pcie_status.ps1 -OutFile C:\\woa_pipa_check\\wifi_pcie_status.txt >> C:\\woa_pipa_check\\wifi_last_run.txt 2>&1",
            "pnputil /enum-devices /class Net /drivers > C:\\woa_pipa_check\\wifi_pnp_net.txt 2>&1",
            "pnputil /enum-devices /problem > C:\\woa_pipa_check\\wifi_problem_devices.txt 2>&1",
            "netsh wlan show drivers > C:\\woa_pipa_check\\wifi_netsh_drivers.txt 2>&1",
            "netsh wlan show interfaces > C:\\woa_pipa_check\\wifi_netsh_interfaces.txt 2>&1",
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\PCI" /s > C:\\woa_pipa_check\\wifi_reg_pci.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\PNP0A08" /s > C:\\woa_pipa_check\\wifi_reg_pci0.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\qcpep_8480\\Parameters" /s > C:\\woa_pipa_check\\wifi_reg_pep.txt 2>&1',
            'wevtutil qe System /q:"*[System[Provider[@Name=\'Microsoft-Windows-Kernel-PnP\'] and (Level=1 or Level=2 or Level=3)]]" /c:50 /f:text > C:\\woa_pipa_check\\wifi_pnp_events.txt 2>&1',
            "echo %date% %time% >> C:\\woa_pipa_check\\wifi_last_run.txt",
            "",
        ]
    )


def build_dump_gpu_cmd() -> str:
    """Build C:\\pipa-logs\\dump_gpu.cmd content for Windows target."""
    return "\r\n".join(
        [
            "@echo off",
            "if not exist C:\\pipa-logs mkdir C:\\pipa-logs",
            "echo ===== PIPA GPU DIAGNOSTICS %date% %time% ===== > C:\\pipa-logs\\gpu-last-run.txt",
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\pipagpu" /s > C:\\pipa-logs\\gpu-pipagpu-reg.txt 2>&1',
            "sc query pipagpu > C:\\pipa-logs\\gpu-pipagpu-sc.txt 2>&1",
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\qcpep_8480\\Parameters" /s > C:\\pipa-logs\\gpu-pep-reg.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\QCDX" /s >> C:\\pipa-logs\\gpu-pep-reg.txt 2>&1',
            "pnputil /enum-devices /class Display /drivers > C:\\pipa-logs\\gpu-display-devices.txt 2>&1",
            "pnputil /enum-devices /problem > C:\\pipa-logs\\gpu-problem-devices.txt 2>&1",
            "pnputil /enum-devices /drivers > C:\\pipa-logs\\gpu-all-devices.txt 2>&1",
            'wevtutil qe System /q:"*[System[Provider[@Name=\'Display\' or @Name=\'DXGKrnl\' or @Name=\'Microsoft-Windows-Kernel-PnP\'] and (Level=1 or Level=2 or Level=3)]]" /c:80 /f:text > C:\\pipa-logs\\gpu-events.txt 2>&1',
            'wevtutil qe System /q:"*[System[Provider[@Name=\'DXGKrnl\']]]" /c:50 /f:text > C:\\pipa-logs\\gpu-dxgkrnl-events.txt 2>&1',
            "dxdiag /t C:\\pipa-logs\\dxdiag.txt",
            "echo %date% %time% >> C:\\pipa-logs\\gpu-last-run.txt",
            "",
        ]
    )


def build_dump_audio_cmd() -> str:
    """Build C:\\woa_pipa_check\\dump_audio.cmd content for Windows target."""
    return "\r\n".join(
        [
            "@echo off",
            "if not exist C:\\woa_pipa_check mkdir C:\\woa_pipa_check",
            "echo ===== PIPA AUDIO DIAGNOSTICS %date% %time% ===== > C:\\woa_pipa_check\\audio_last_run.txt",
            "pnputil /enum-devices /class Media /drivers > C:\\woa_pipa_check\\audio_pnp_media.txt 2>&1",
            "pnputil /enum-devices /class AudioEndpoint /drivers > C:\\woa_pipa_check\\audio_pnp_audioendpoint.txt 2>&1",
            "pnputil /enum-devices /class System /drivers > C:\\woa_pipa_check\\audio_pnp_system.txt 2>&1",
            "pnputil /enum-devices /problem > C:\\woa_pipa_check\\audio_problem_devices.txt 2>&1",
            "pnputil /enum-devices /drivers > C:\\woa_pipa_check\\audio_all_drivers.txt 2>&1",
            'powershell -NoProfile -Command "Get-CimInstance -ClassName Win32_SoundDevice | Format-List *" > C:\\woa_pipa_check\\audio_cim_sound.txt 2>&1',
            "dir C:\\Windows\\System32\\drivers\\aw882xx_acf.bin > C:\\woa_pipa_check\\audio_fw_files.txt 2>&1",
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\PIPA8826" /s > C:\\woa_pipa_check\\audio_reg_pipaamp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\pipaamp" /s >> C:\\woa_pipa_check\\audio_reg_pipaamp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Services\\qcpep_8480\\Parameters" /s > C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM251B" /s >> C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM251D" /s >> C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM2560" /s >> C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM258A" /s >> C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM0190" /s >> C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            'reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\QCOM2511" /s >> C:\\woa_pipa_check\\audio_reg_adsp.txt 2>&1',
            "(for %%S in (qcpep_8480 qcPILC qcsubsys qcslimbus qcadcm qcauddev QCAUD qcadsprpc qcadsprpcd pipaamp Audiosrv AudioEndpointBuilder) do @sc query %%S) > C:\\woa_pipa_check\\audio_services_status.txt 2>&1",
            'wevtutil qe System /q:"*[System[Provider[@Name=\'Microsoft-Windows-Kernel-PnP\'] and (Level=1 or Level=2 or Level=3)]]" /c:50 /f:text > C:\\woa_pipa_check\\audio_pnp_events.txt 2>&1',
            'wevtutil qe System /q:"*[System[Provider[@Name=\'Microsoft-Windows-DriverFrameworks-KernelMode\']]]" /c:50 /f:text >> C:\\woa_pipa_check\\audio_pnp_events.txt 2>&1',
            "echo %date% %time% >> C:\\woa_pipa_check\\audio_last_run.txt",
            "",
        ]
    )


def probe_hivex_genpass_cleanup(
    sys_hive: Path,
    enable_fast_charge_pump: int,
    force_genpass: bool,
    disable_battery_child: int = 0,
    include_genpass: bool = True,
    audio: bool = False,
    enable_speaker_amp: int = 1,
) -> Optional[str]:
    """Inspect offline SYSTEM hive for genpass/NULL QCOM257D/QCOM250D instances and PIPA2597/PIPA6390/PIPA8826 params."""
    tool = shutil.which("hivexregedit")
    if not tool:
        return None

    cleanup_instances: List[str] = []
    pipa2597_dp_keys: List[str] = []
    pipa6390_dp_keys: List[str] = []
    pipa8826_dp_keys: List[str] = []
    reinstall_instances: List[str] = []

    acpi_ids: List[str] = []
    if include_genpass:
        acpi_ids.extend(("QCOM257D", "QCOM250D", "PIPA2597", "PIPA6390"))
    if audio:
        acpi_ids.append("PIPA8826")

    for acpi_id in acpi_ids:
        sub = f"ControlSet001\\Enum\\ACPI\\{acpi_id}"
        proc = subprocess.run(
            [tool, "--export", "--prefix", "HKEY_LOCAL_MACHINE\\SYSTEM", str(sys_hive), sub],
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.returncode != 0 or not proc.stdout.strip():
            continue

        cur_key = ""
        cur_vals: Dict[str, str] = {}

        def _flush() -> None:
            if not cur_key:
                return
            parts = cur_key.split("\\")
            # Exact instance node: HKEY_LOCAL_MACHINE\SYSTEM\ControlSet001\Enum\ACPI\<ID>\<INSTANCE>
            if len(parts) != 7:
                return
            if acpi_id == "PIPA2597":
                pipa2597_dp_keys.append(cur_key + "\\Device Parameters")
                return
            if acpi_id == "PIPA6390":
                pipa6390_dp_keys.append(cur_key + "\\Device Parameters")
                return
            if acpi_id == "PIPA8826":
                pipa8826_dp_keys.append(cur_key + "\\Device Parameters")
                return
            svc_raw = cur_vals.get("service", "")
            drv_raw = cur_vals.get("driver", "")
            cfg_raw = cur_vals.get("configflags", "").lower()
            is_genpass = ("genpass" in svc_raw.lower()) or ("genpass" in drv_raw.lower())
            is_null = (not svc_raw) and (cfg_raw in ("", "dword:00000000", "dword:0"))
            if is_genpass or is_null:
                cleanup_instances.append(cur_key)
            else:
                reinstall_instances.append(cur_key)

        for raw_line in proc.stdout.splitlines():
            line = raw_line.strip()
            if line.startswith("[") and line.endswith("]"):
                _flush()
                cur_key = line[1:-1]
                cur_vals = {}
            elif "=" in line and line.startswith('"'):
                k, v = line.split("=", 1)
                cur_vals[k.strip('"').lower()] = v.strip().strip('"')
        _flush()

    if include_genpass and not cleanup_instances and force_genpass:
        reinstall_set = {k.lower() for k in reinstall_instances}
        for default_key in (
            "HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ACPI\\QCOM257D\\2&daba3ff&0",
            "HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\Enum\\ACPI\\QCOM250D\\0",
        ):
            if default_key.lower() not in reinstall_set:
                cleanup_instances.append(default_key)

    if (
        not cleanup_instances
        and not reinstall_instances
        and not pipa2597_dp_keys
        and not pipa6390_dp_keys
        and not pipa8826_dp_keys
    ):
        return None

    lines = ["Windows Registry Editor Version 5.00", ""]
    for key in cleanup_instances:
        lines.extend(
            [
                f"[{key}]",
                '"Service"=-',
                '"Driver"=-',
                '"Class"=-',
                '"ClassGUID"=-',
                '"Mfg"=-',
                '"DeviceDesc"=-',
                '"ConfigFlags"=dword:00000020',
                "",
            ]
        )
    for key in reinstall_instances:
        lines.extend([f"[{key}]", '"ConfigFlags"=dword:00000020', ""])
    for dp_key in pipa2597_dp_keys:
        lines.extend([f"[{dp_key}]", f'"EnableFastChargePump"=dword:{enable_fast_charge_pump:08x}', ""])
    for dp_key in pipa6390_dp_keys:
        lines.extend([f"[{dp_key}]", f'"DisableBatteryChild"=dword:{disable_battery_child:08x}', ""])
    for dp_key in pipa8826_dp_keys:
        lines.extend([f"[{dp_key}]", f'"EnableSpeakerAmp"=dword:{enable_speaker_amp:08x}', ""])
    return "\r\n".join(lines)


def apply_hivexregedit(hive_path: Path, reg_text: str, prefix: str) -> None:
    tool = shutil.which("hivexregedit")
    if not tool:
        raise RuntimeError("hivexregedit not found in PATH")
    clean_reg = reg_text.replace("\r\n", "\n")
    proc = subprocess.run(
        [tool, "--merge", "--prefix", prefix, str(hive_path)],
        input=clean_reg,
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"hivexregedit failed on {hive_path}: {proc.stderr.strip() or proc.stdout.strip()}")


def copy_driver_tree(src: Path, dst: Path) -> Tuple[int, List[str]]:
    copied = 0
    skipped: List[str] = []
    dst.mkdir(parents=True, exist_ok=True)
    for root, _, files in os.walk(src):
        rel_dir = Path(root).relative_to(src)
        out_dir = dst / rel_dir
        out_dir.mkdir(parents=True, exist_ok=True)
        for fname in sorted(files):
            if fname.lower() in UNSAFE_FILENAME_BLOCKLIST or fname.lower().endswith(".ppkg"):
                skipped.append(str(Path(root) / fname))
                continue
            shutil.copy2(Path(root) / fname, out_dir / fname)
            copied += 1
    return copied, skipped


def run_staging(args: argparse.Namespace) -> int:
    win_root = Path(args.win_root).resolve()
    artifacts_dir = Path(args.artifacts_dir).resolve() if args.artifacts_dir else None
    staged_dir = Path(args.staged_dir).resolve() if args.staged_dir else None
    raw_kona_drv = Path(args.kona_drivers).resolve() if args.kona_drivers else None
    raw_kona_root = Path(args.kona_root).resolve() if args.kona_root else None
    kona_drivers, kona_root = resolve_kona_paths(raw_kona_drv, raw_kona_root)
    firmware_dir = Path(args.firmware_dir).resolve() if args.firmware_dir else None
    touch_fw_dir = Path(args.touch_fw).resolve() if args.touch_fw else None
    bt_fw_dir = Path(args.bt_fw).resolve() if args.bt_fw else None
    cert_cer = Path(args.cert_cer).resolve() if args.cert_cer else None
    unattend_base = Path(args.unattend).resolve() if args.unattend else DEFAULT_UNATTEND
    batches = [Path(b).resolve() for b in args.batch] if args.batch else ([DEFAULT_BATCH_BASE] if kona_drivers else [])
    extra_dirs = [Path(e).resolve() for e in args.extra_driver_dir]

    typec_battery = bool(args.typec_battery or args.all)
    wifi = bool(args.wifi or args.wifi_driver_dir or args.all)
    wifi_driver_dir = Path(args.wifi_driver_dir).resolve() if args.wifi_driver_dir else None
    effective_gpu_stage = "gpu" if (args.all and args.gpu_stage == "none") else args.gpu_stage
    use_pipagpu = (effective_gpu_stage in ("deps", "gpu")) and (not args.no_pipagpu)
    audio = bool(args.audio or (args.all and staged_dir is not None and (staged_dir / "audio_pipa").is_dir()))
    cdsp = bool(args.cdsp or (args.all and staged_dir is not None and (staged_dir / "cdsp_video_pipa").is_dir()))
    art_base = (
        (artifacts_dir / "pipa-drivers-arm64")
        if (artifacts_dir and (artifacts_dir / "pipa-drivers-arm64").is_dir())
        else artifacts_dir
    )
    hall = bool(args.hall or (args.all and art_base is not None and (art_base / "pipahall").is_dir()))
    tools_requested = bool(args.tools or args.tools_autostart)
    tools_files, tools_warnings = (
        discover_user_tools(artifacts_dir)
        if (tools_requested or (args.all and artifacts_dir is not None))
        else ([], [])
    )
    if args.all and not tools_requested:
        # Don't warn under --all if optional user-mode tools aren't built yet
        tools_warnings = []
    has_gpu_logs = effective_gpu_stage in ("deps", "gpu")

    execute = bool(args.apply or args.execute)

    if not win_root.is_dir():
        if execute and args.allow_empty_target:
            pass
        elif not execute:
            print(f"[DRY-RUN NOTE] Target Windows root does not exist yet: {win_root}")
        else:
            raise FileNotFoundError(f"Target Windows root directory not found: {win_root}")

    sys_hive = win_root / "Windows" / "System32" / "config" / "SYSTEM"
    sw_hive = win_root / "Windows" / "System32" / "config" / "SOFTWARE"
    if win_root.is_dir() and not args.allow_empty_target and not sys_hive.is_file():
        raise FileNotFoundError(
            f"Target {win_root} does not look like an applied Windows partition (missing {sys_hive}). "
            "Pass --allow-empty-target for staging-directory tests."
        )

    packages, pkg_warnings = discover_driver_sources(
        artifacts_dir=artifacts_dir,
        staged_dir=staged_dir,
        kona_drivers=kona_drivers,
        batches=batches,
        extra_dirs=extra_dirs,
        gpu_stage=effective_gpu_stage,
        kona_root=kona_root,
        typec_battery=typec_battery,
        battery_driver=args.battery_driver,
        wifi=wifi,
        wifi_driver_dir=wifi_driver_dir,
        audio=audio,
        hall=hall,
        cdsp=cdsp,
        include_slpi=args.include_slpi,
        include_spss=args.include_spss,
    )
    fw_files, fw_warnings = discover_firmware_files(
        firmware_dir,
        touch_fw_dir,
        bt_fw_dir,
        artifacts_dir=artifacts_dir,
        staged_dir=staged_dir,
        use_pipagpu=use_pipagpu,
        audio=audio,
    )
    cer_path, gop_reg_path = find_support_files(artifacts_dir, staged_dir, cert_cer)

    driver_win_paths = [r"C:\pipa-drivers"]
    for rel, _ in packages:
        driver_win_paths.append("C:\\pipa-drivers\\" + rel.replace("/", "\\"))

    unattend_xml = build_unattend_xml(
        base_unattend=unattend_base,
        driver_windows_paths=driver_win_paths,
        has_cert=cer_path is not None,
        has_gop_reg=gop_reg_path is not None,
        display_keep_on=args.display_keep_on,
        install_drivers_firstboot=not args.no_firstboot_pnp,
        password=args.password,
        timezone=args.timezone,
        typec_battery=typec_battery,
        battery_driver=args.battery_driver,
        usb_typec_keep_on=args.usb_typec_keep_on,
        enable_fast_charge_pump=args.enable_fast_charge_pump,
        wifi=wifi,
        pcie_keep_on=args.pcie_keep_on,
        wcn_vote_ldo16a=args.wcn_vote_ldo16a,
        use_pipagpu=use_pipagpu,
        force_gx_on=args.force_gx_on,
        audio=audio,
        audio_keep_on=args.audio_keep_on,
        tert_tdm_pin_init=args.tert_tdm_pin_init,
        enable_speaker_amp=args.enable_speaker_amp,
        cdsp=cdsp,
        enable_cpu_dvfs=args.enable_cpu_dvfs,
        enable_qmp_load_state=args.enable_qmp_load_state,
        staged_tool_names=[exe for exe, _ in tools_files],
        tools_autostart=bool(args.tools_autostart),
    )
    sys_reg_txt, sw_reg_txt = build_offline_reg_files(
        display_keep_on=args.display_keep_on,
        has_gpu_logs=has_gpu_logs,
        typec_battery=typec_battery,
        battery_driver=args.battery_driver,
        usb_typec_keep_on=args.usb_typec_keep_on,
        enable_fast_charge_pump=args.enable_fast_charge_pump,
        wifi=wifi,
        pcie_keep_on=args.pcie_keep_on,
        wcn_vote_ldo16a=args.wcn_vote_ldo16a,
        use_pipagpu=use_pipagpu,
        force_gx_on=args.force_gx_on,
        audio=audio,
        audio_keep_on=args.audio_keep_on,
        tert_tdm_pin_init=args.tert_tdm_pin_init,
        enable_speaker_amp=args.enable_speaker_amp,
        cdsp=cdsp,
        enable_cpu_dvfs=args.enable_cpu_dvfs,
        enable_qmp_load_state=args.enable_qmp_load_state,
    )

    print("=== woa-pipa Offline Driver & Unattend Stager ===")
    print(f"Mode           : {'APPLY (WRITING TO TARGET)' if execute else 'DRY-RUN (no changes written)'}")
    print(f"Target root    : {win_root}")
    print(f"Type-C/Battery : {'enabled' if typec_battery else 'disabled'} (battery_driver={args.battery_driver}, UsbTypecKeepOn={args.usb_typec_keep_on}, EnableFastChargePump={args.enable_fast_charge_pump})")
    print(f"Wi-Fi (PCIe0)  : {'enabled' if wifi else 'disabled'} (PcieKeepOn={args.pcie_keep_on}, WcnVoteLdo16a={args.wcn_vote_ldo16a})")
    print(f"Audio          : {'enabled' if audio else 'disabled'} (AudioKeepOn={args.audio_keep_on}, TertTdmPinInit={args.tert_tdm_pin_init}, EnableSpeakerAmp={args.enable_speaker_amp})")
    print(f"Hall Lid       : {'enabled' if hall else 'disabled'}")
    print(f"CDSP / Video   : {'enabled' if cdsp else 'disabled'} (EnableCpuDvfs={args.enable_cpu_dvfs}, EnableQmpLoadState={args.enable_qmp_load_state}, SLPI={args.include_slpi}, SPSS={args.include_spss})")
    print(f"User Tools     : {len(tools_files)} staged (autostart={'enabled' if args.tools_autostart else 'disabled'})")
    for exe_name, src_exe in tools_files:
        print(f"  - {src_exe} -> <win>/pipa-tools/{exe_name}")
    print(f"GPU stage      : {effective_gpu_stage} (pipagpu={'enabled' if use_pipagpu else 'disabled'}, ForceGxOn={args.force_gx_on})")
    print(f"Driver packages: {len(packages)}")
    for rel, src in packages:
        print(f"  - {src} -> <win>/pipa-drivers/{rel}")
    print(f"Firmware blobs : {len(fw_files)}")
    for src, dst_name in fw_files:
        print(f"  - {src} -> <win>/Windows/System32/drivers/{dst_name}")
    print(f"Test cert (.cer): {cer_path if cer_path else 'none'}")
    print(f"GOP handoff reg : {gop_reg_path if gop_reg_path else 'none'}")
    print(f"Offline hivex   : {'available' if shutil.which('hivexregedit') else 'not found (will rely on generated .reg + specialize/first-boot)'}")

    for w in pkg_warnings + fw_warnings + tools_warnings:
        print(f"WARNING: {w}")

    if not execute:
        print("\n[DRY-RUN] Preview of generated <win>/Windows/Panther/unattend.xml (first 35 lines):")
        for line in unattend_xml.splitlines()[:35]:
            print(f"  {line}")
        print("[DRY-RUN] Re-run with --apply (or --execute) to write staged files.")
        return 0

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    drivers_dst = win_root / "pipa-drivers"
    panther_dir = win_root / "Windows" / "Panther"
    sys32_drivers = win_root / "Windows" / "System32" / "drivers"
    pipa_logs_dir = win_root / "pipa-logs"

    win_root.mkdir(parents=True, exist_ok=True)
    drivers_dst.mkdir(parents=True, exist_ok=True)
    panther_dir.mkdir(parents=True, exist_ok=True)
    sys32_drivers.mkdir(parents=True, exist_ok=True)
    pipa_logs_dir.mkdir(parents=True, exist_ok=True)

    # Back up existing unattend.xml and registry config before edits
    existing_unattend = panther_dir / "unattend.xml"
    backup_dir = win_root / f"pipa-offline-backup-{stamp}"
    if existing_unattend.is_file() or (win_root / "Windows" / "System32" / "config").is_dir():
        backup_dir.mkdir(parents=True, exist_ok=True)
        if existing_unattend.is_file():
            shutil.copy2(existing_unattend, backup_dir / "unattend.xml")
        cfg_dir = win_root / "Windows" / "System32" / "config"
        if cfg_dir.is_dir() and args.apply_offline_reg and shutil.which("hivexregedit"):
            shutil.copytree(cfg_dir, backup_dir / "config", dirs_exist_ok=True)

    total_files = 0
    for rel, src in packages:
        copied, skipped = copy_driver_tree(src, drivers_dst / rel)
        total_files += copied
        for sk in skipped:
            print(f"BLOCKED unsafe package artifact: {sk}")

    for src, dst_name in fw_files:
        shutil.copy2(src, sys32_drivers / dst_name)
        total_files += 1

    if tools_files:
        tools_dst = win_root / "pipa-tools"
        tools_dst.mkdir(parents=True, exist_ok=True)
        for exe_name, src_exe in tools_files:
            shutil.copy2(src_exe, tools_dst / exe_name)
            total_files += 1

    if cer_path:
        shutil.copy2(cer_path, drivers_dst / "pipa_test_cert.cer")
        total_files += 1
    if gop_reg_path:
        shutil.copy2(gop_reg_path, drivers_dst / "pipa_panel_gop_handoff.reg")
        total_files += 1

    (drivers_dst / "pipa_offline_system.reg").write_text(sys_reg_txt, encoding="ascii")
    (drivers_dst / "pipa_offline_software.reg").write_text(sw_reg_txt, encoding="ascii")
    if typec_battery or args.cleanup_genpass:
        (drivers_dst / "pipa_typec_genpass_cleanup.reg").write_text(build_genpass_cleanup_reg(), encoding="ascii")
    existing_unattend.write_text(unattend_xml, encoding="utf-8")

    dump_cmd = "\r\n".join(
        [
            "@echo off",
            "if not exist C:\\pipa-logs mkdir C:\\pipa-logs",
            "pnputil /enum-devices /problem > C:\\pipa-logs\\problem-devices.txt 2>&1",
            "pnputil /enum-devices /drivers > C:\\pipa-logs\\all-devices.txt 2>&1",
            "echo %date% %time% > C:\\pipa-logs\\last-run.txt",
            "",
        ]
    )
    (pipa_logs_dir / "dump.cmd").write_text(dump_cmd, encoding="ascii")
    if has_gpu_logs:
        (pipa_logs_dir / "dump_gpu.cmd").write_text(build_dump_gpu_cmd(), encoding="ascii")
    if typec_battery:
        check_dir = win_root / "woa_pipa_check"
        check_dir.mkdir(parents=True, exist_ok=True)
        (check_dir / "dump_typec_battery.cmd").write_text(build_dump_typec_battery_cmd(), encoding="ascii")
    if wifi:
        check_dir = win_root / "woa_pipa_check"
        check_dir.mkdir(parents=True, exist_ok=True)
        ps1_src = REPO_ROOT / "scripts" / "windows" / "read_pcie_status.ps1"
        if ps1_src.is_file():
            shutil.copy2(ps1_src, check_dir / "read_pcie_status.ps1")
        (check_dir / "dump_wifi.cmd").write_text(build_dump_wifi_cmd(), encoding="ascii")
    if audio:
        check_dir = win_root / "woa_pipa_check"
        check_dir.mkdir(parents=True, exist_ok=True)
        (check_dir / "dump_audio.cmd").write_text(build_dump_audio_cmd(), encoding="ascii")

    if args.apply_offline_reg:
        if not shutil.which("hivexregedit"):
            print("WARNING: --apply-offline-reg requested, but hivexregedit is not installed; skipping direct hive merge (specialize RunSynchronous will apply settings at first boot).")
        else:
            if sys_hive.is_file():
                apply_hivexregedit(sys_hive, sys_reg_txt, "HKEY_LOCAL_MACHINE\\SYSTEM")
                if gop_reg_path:
                    gop_txt = gop_reg_path.read_text(encoding="ascii", errors="ignore")
                    gop_txt = gop_txt.replace(
                        "HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\",
                        "HKEY_LOCAL_MACHINE\\SYSTEM\\ControlSet001\\",
                    )
                    apply_hivexregedit(sys_hive, gop_txt, "HKEY_LOCAL_MACHINE\\SYSTEM")
                if typec_battery or args.cleanup_genpass or audio:
                    genpass_reg = probe_hivex_genpass_cleanup(
                        sys_hive,
                        enable_fast_charge_pump=args.enable_fast_charge_pump,
                        force_genpass=args.cleanup_genpass,
                        disable_battery_child=(1 if args.battery_driver == "kona" else 0),
                        include_genpass=bool(typec_battery or args.cleanup_genpass),
                        audio=audio,
                        enable_speaker_amp=args.enable_speaker_amp,
                    )
                    if genpass_reg:
                        apply_hivexregedit(sys_hive, genpass_reg, "HKEY_LOCAL_MACHINE\\SYSTEM")
                print(f"Merged offline SYSTEM registry edits into {sys_hive}")
            if sw_hive.is_file():
                apply_hivexregedit(sw_hive, sw_reg_txt, "HKEY_LOCAL_MACHINE\\SOFTWARE")
                print(f"Merged offline SOFTWARE registry edits into {sw_hive}")

    print(f"\nStaging complete: {total_files} files copied, unattend.xml written to {existing_unattend}")
    return 0


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--win-root", required=True, help="Mounted or target Windows root path (e.g., /mnt/pipa_win)")
    ap.add_argument("--artifacts-dir", help="Path to CI pipa-drivers-arm64 artifact directory")
    ap.add_argument("--staged-dir", help="Path to staged_drivers output from prepare_pipa_gpu_driver.py")
    ap.add_argument("--kona-drivers", help="Path to user-supplied kona_bsp/Drivers directory")
    ap.add_argument("--kona-root", help="Path to user-supplied kona_bsp root directory (contains Drivers/ and Extensions/)")
    ap.add_argument("--batch", action="append", default=[], help="Driver batch list file (repeatable; defaults to batch_base.txt if --kona-drivers is given)")
    ap.add_argument("--firmware-dir", help="Path to user-supplied pipa_firmware directory (containing touch/ and bt/)")
    ap.add_argument("--touch-fw", help="Directory containing nt36532_csot.bin / nt36532_tianma.bin")
    ap.add_argument("--bt-fw", help="Directory containing htbtfw20.tlv / htnv20.bin")
    ap.add_argument("--cert-cer", help="Explicit path to pipa_test_cert.cer")
    ap.add_argument("--extra-driver-dir", action="append", default=[], help="Additional driver directory to stage (repeatable)")
    ap.add_argument("--gpu-stage", choices=("none", "deps", "gpu"), default="none", help="Include staged GPU _DEP drivers ('deps') or full qcdx8250_pipa ('gpu')")
    ap.add_argument("--no-pipagpu", action="store_true", help="Do not stage boot-start pipagpu.sys, a650_zap.*, or Services\\pipagpu during GPU deps/gpu stages")
    ap.add_argument("--force-gx-on", type=int, choices=(0, 1), default=0, help="ForceGxOn registry value for Services\\pipagpu (default: 0)")
    ap.add_argument("--typec-battery", action="store_true", help="Include Kona Type-C/Battery INFs (batch_typec_battery.txt), custom pipausbc/pipabatt, UsbTypecKeepOn/EnableFastChargePump defaults, and dump_typec_battery.cmd")
    ap.add_argument(
        "--battery-driver",
        choices=("pipafg", "kona", "both"),
        default="pipafg",
        help="Select Windows battery miniclass when --typec-battery/--all is enabled: "
             "'pipafg' (default, native SPMI pipafg; skips Kona qcbattmngr/qcbattminiclass), "
             "'kona' (Kona BSP qcbattmngr/qcbattminiclass; omits pipafg and sets pipapwr DisableBatteryChild=1), "
             "or 'both' (stages both for A/B debugging; may show two batteries)",
    )
    ap.add_argument("--wifi", action="store_true", help="Enable QCA6390 PCIe0 Wi-Fi defaults (PcieKeepOn/WcnVoteLdo16a), auto-discover staged_drivers/qca6390_wifi_arm64, and stage read_pcie_status.ps1 + dump_wifi.cmd")
    ap.add_argument("--wifi-driver-dir", help="Explicit directory containing WHQL-signed QCA6390 (PCI\\VEN_17CB&DEV_1101) ARM64 driver package (implies --wifi)")
    ap.add_argument("--audio", action="store_true", help="Include Kona Audio INFs (batch_audio.txt), staged_drivers/audio_pipa, pipaamp, aw882xx_acf.bin, AudioKeepOn/TertTdmPinInit/EnableSpeakerAmp, and dump_audio.cmd")
    ap.add_argument("--hall", action="store_true", help="Include CI-built pipahall (ACPI\\PIPA0C0D magnetic cover Hall lid sensor driver)")
    ap.add_argument("--cdsp", action="store_true", help="Include staged_drivers/cdsp_video_pipa (Hexagon 698 CDSP, Venus video, FastRPC, and Kona SoC drivers) plus EnableCpuDvfs/EnableQmpLoadState")
    ap.add_argument("--include-slpi", action="store_true", help="With --cdsp/--all, also stage re-signed slpi_ext/qcsubsys_ext_scss8250.inf")
    ap.add_argument("--include-spss", action="store_true", help="With --cdsp/--all, also stage SecurityProcessor/qcsp8250.inf (disabled by default)")
    ap.add_argument("--tools", action="store_true", help="Stage ARM64 user-mode tools (pipa-control.exe, pipa-brightness.exe, pipa-audio-sync.exe) from artifacts_dir into C:\\pipa-tools\\")
    ap.add_argument("--tools-autostart", action="store_true", help="With --tools/--all, register FirstLogonCommands Windows logon scheduled task(s) for staged user-mode tools (implies --tools)")
    ap.add_argument("--enable-cpu-dvfs", type=int, choices=(0, 1), default=1, help="EnableCpuDvfs registry value for qcpep/qcpep_8480 when --cdsp is enabled (default: 1)")
    ap.add_argument("--enable-qmp-load-state", type=int, choices=(0, 1), default=1, help="EnableQmpLoadState registry value for qcpep/qcpep_8480 when --cdsp is enabled (default: 1)")
    ap.add_argument("--all", action="store_true", help="Stage full pipa stack (implies --typec-battery, --wifi, --gpu-stage gpu when omitted, --hall/--tools when present in artifacts_dir, and --audio/--cdsp when staged_dir packages exist)")
    ap.add_argument("--display-keep-on", type=int, choices=(0, 1), default=1, help="GpuDisplayKeepOn registry value for qcpep/qcpep_8480 (default: 1)")
    ap.add_argument("--usb-typec-keep-on", type=int, choices=(0, 1), default=1, help="UsbTypecKeepOn registry value for qcpep/qcpep_8480 (default: 1)")
    ap.add_argument("--enable-fast-charge-pump", type=int, choices=(0, 1), default=0, help="EnableFastChargePump registry value for pipabatt (default: 0, safe monitor-only)")
    ap.add_argument("--pcie-keep-on", type=int, choices=(0, 1), default=1, help="PcieKeepOn registry value for qcpep/qcpep_8480 (default: 1)")
    ap.add_argument("--wcn-vote-ldo16a", type=int, choices=(0, 1), default=1, help="WcnVoteLdo16a registry value for qcpep/qcpep_8480 (default: 1)")
    ap.add_argument("--audio-keep-on", type=int, choices=(0, 1), default=1, help="AudioKeepOn registry value for qcpep/qcpep_8480 (default: 1)")
    ap.add_argument("--tert-tdm-pin-init", type=int, choices=(0, 1), default=1, help="TertTdmPinInit registry value for qcpep/qcpep_8480 (default: 1)")
    ap.add_argument("--enable-speaker-amp", type=int, choices=(0, 1), default=1, help="EnableSpeakerAmp registry value for pipaamp (default: 1)")
    ap.add_argument("--cleanup-genpass", action="store_true", help="Stage/merge offline genpass.inf cleanup for ACPI\\QCOM257D and ACPI\\QCOM250D even if hivexregedit --export is unavailable")
    ap.add_argument("--unattend", help=f"Base unattend.xml template (default: {DEFAULT_UNATTEND})")
    ap.add_argument("--password", help="Override local 'pipa' account password in unattend.xml")
    ap.add_argument("--timezone", help="Override Windows TimeZone in unattend.xml")
    ap.add_argument("--no-firstboot-pnp", action="store_true", help="Do not add pnputil first-logon install fallback in FirstLogonCommands")
    ap.add_argument("--apply-offline-reg", action="store_true", help="Merge SYSTEM/SOFTWARE .reg edits directly into Windows\\System32\\config via hivexregedit")
    ap.add_argument("--allow-empty-target", action="store_true", help="Allow staging into a directory that does not yet contain Windows\\System32\\config\\SYSTEM")
    ap.add_argument("--dry-run", action="store_true", help="Preview staged changes without writing (default unless --apply or --execute is given)")
    ap.add_argument("--apply", action="store_true", help="Execute staging writes to --win-root")
    ap.add_argument("--execute", action="store_true", help="Alias for --apply")
    return ap


def main(argv: Optional[List[str]] = None) -> int:
    ap = build_arg_parser()
    args = ap.parse_args(argv)
    if args.dry_run and (args.apply or args.execute):
        ap.error("--dry-run cannot be combined with --apply or --execute")
    return run_staging(args)


if __name__ == "__main__":
    raise SystemExit(main())

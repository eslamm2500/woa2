# Phase 17: Offline staging and online verification for fTPM 2.0 (SPU/SPSS/TrEE),
# Spectra 380 Cameras (ov13b10 rear + front), and NFC (nq@28 on i2c1) on Xiaomi Pad 6 (pipa).
#
# Offline modes (StageFtpm, StageCamera, StageAll, Dump) run on the host Windows PC while the
# tablet is in UEFI Mass Storage mode (using pipa_disk_lib.ps1 for 4K-sector GPT discovery).
# Online mode (VerifyOnline) runs directly on the booted Xiaomi Pad 6 in Windows 11 ARM64.
param(
  [ValidateSet('StageFtpm', 'StageCamera', 'StageAll', 'VerifyOnline', 'Dump')]
  [string]$Mode = 'VerifyOnline',
  [switch]$IncludeSpss,
  [switch]$AllowBitLockerAutoEncrypt,
  [string]$WorkspaceRoot = '',
  [string]$KonaBspDir = '',
  [string]$StagedDriversDir = '',
  [switch]$SkipSnapshot,
  [switch]$NoPause
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $root '..\..')).Path
$woaRoot = if ($WorkspaceRoot) { $WorkspaceRoot } else { (Resolve-Path (Join-Path $repoRoot '..')).Path }
$stamp = Get-Date -Format 'yyyyMMdd_HHmm'
$logsDir = Join-Path $root 'logs'
New-Item -ItemType Directory -Force $logsDir | Out-Null

$transcriptStarted = $false
try {
  Start-Transcript -Path (Join-Path $logsDir "phase17_${Mode}_$stamp.log") -Force | Out-Null
  $transcriptStarted = $true
} catch {
  Write-Host "WARNING: Could not start transcript: $_" -ForegroundColor Yellow
}

$script:LoadedHives = @{}
$script:WinDrive = ''
$script:WinDiskNumber = -1
$script:WinPartNumber = -1
$script:AddedAccessPath = $false

$VERIFY_P17_PS1 = @'
param(
  [string]$OutFile = 'C:\woa_pipa_check\ftpm_cam_nfc_report.txt'
)
$ErrorActionPreference = 'Continue'
$outDir = Split-Path $OutFile -Parent
if ($outDir) { New-Item -ItemType Directory -Force $outDir | Out-Null }

$lines = New-Object System.Collections.Generic.List[string]
function Add-Line([string]$Text, [string]$Color = 'White') {
  $lines.Add($Text)
  Write-Host $Text -ForegroundColor $Color
}

Add-Line "======================================================================" 'Cyan'
Add-Line "Xiaomi Pad 6 (pipa / SM8250-AC) fTPM 2.0, Cameras & NFC Verification" 'Cyan'
Add-Line "Timestamp: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')" 'Cyan'
Add-Line "======================================================================" 'Cyan'

$allPnp = @(Get-PnpDevice -ErrorAction SilentlyContinue)

# 1. fTPM 2.0 / SPU / SPSS / TrEE / BitLocker / Windows Hello
Add-Line "`n[1] fTPM 2.0, Security Processor (SPU/SPSS), TrEE & BitLocker" 'Yellow'
try {
  $tpm = Get-Tpm -ErrorAction Stop
  $tpmColor = if ($tpm.TpmPresent -and $tpm.TpmReady) { 'Green' } else { 'DarkYellow' }
  Add-Line ("  TPM: Present={0} Ready={1} Enabled={2} Activated={3} Owned={4} MfgVer={5}" -f `
    $tpm.TpmPresent, $tpm.TpmReady, $tpm.TpmEnabled, $tpm.TpmActivated, $tpm.TpmOwned, $tpm.ManufacturerVersion) $tpmColor
} catch {
  Add-Line ("  [INFO] Get-Tpm unavailable (requires Administrator or TPM device): {0}" -f $_.Exception.Message) 'DarkYellow'
}

$secIds = @(
  @{ Pattern = '*MSFT0101*'; Label = 'ACPI TPM 2.0 (MSFT0101)' },
  @{ Pattern = '*QCOM2592*'; Label = 'SPU Security Processor (qcsp8250)' },
  @{ Pattern = '*QCOM2599*'; Label = 'SPSS Subsystem (qcsubsys)' },
  @{ Pattern = '*QCOM2532*'; Label = 'TrEE / Crypto / HDCP (QcTrEE8250)' },
  @{ Pattern = '*QCOM250C*'; Label = 'SCM TrustZone SMC (qcscm8250)' }
)
foreach ($item in $secIds) {
  $hits = @($allPnp | Where-Object { $_.InstanceId -like $item.Pattern })
  if ($hits.Count -eq 0) {
    Add-Line ("  [MISS] {0} ({1}): not enumerated" -f $item.Label, $item.Pattern) 'DarkGray'
  } else {
    foreach ($h in $hits) {
      $c = if ($h.Status -eq 'OK') { 'Green' } else { 'Red' }
      Add-Line ("  [{0}] {1}: {2} (Problem={3})" -f $h.Status, $item.Label, $h.FriendlyName, $h.Problem) $c
    }
  }
}

$blReg = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\BitLocker' -ErrorAction SilentlyContinue
Add-Line ("  BitLocker PreventDeviceEncryption = {0}" -f $blReg.PreventDeviceEncryption)
try {
  $blVols = @(Get-BitLockerVolume -ErrorAction Stop)
  foreach ($v in $blVols) {
    Add-Line ("  BitLocker {0}: Protection={1} Status={2}" -f $v.MountPoint, $v.ProtectionStatus, $v.VolumeStatus)
  }
} catch {
  Add-Line "  [INFO] Get-BitLockerVolume unavailable on this SKU/session." 'DarkGray'
}

# 2. Cameras (ov13b10 rear + front + Spectra 380 ISP)
Add-Line "`n[2] Cameras (ov13b10 Rear + Front) & Spectra 380 ISP" 'Yellow'
$camIds = @(
  @{ Pattern = '*QCOM2528*'; Label = 'Spectra 380 Camera ISP (qccamisp8250)' },
  @{ Pattern = '*QCOM2529*'; Label = 'Camera Platform / CCI' },
  @{ Pattern = '*QCOM252A*'; Label = 'Camera MIPI CSI' }
)
foreach ($item in $camIds) {
  $hits = @($allPnp | Where-Object { $_.InstanceId -like $item.Pattern })
  if ($hits.Count -eq 0) {
    Add-Line ("  [MISS] {0} ({1}): not enumerated" -f $item.Label, $item.Pattern) 'DarkGray'
  } else {
    foreach ($h in $hits) {
      $c = if ($h.Status -eq 'OK') { 'Green' } else { 'DarkYellow' }
      Add-Line ("  [{0}] {1}: {2} (Problem={3})" -f $h.Status, $item.Label, $h.FriendlyName, $h.Problem) $c
    }
  }
}
$camClass = @($allPnp | Where-Object { $_.Class -in @('Camera', 'Image') })
Add-Line ("  PnP Camera/Image devices enumerated: {0}" -f $camClass.Count)
foreach ($d in $camClass) {
  $c = if ($d.Status -eq 'OK') { 'Green' } else { 'DarkYellow' }
  Add-Line ("    [{0}] {1} | {2} (Problem={3})" -f $d.Status, $d.FriendlyName, $d.InstanceId, $d.Problem) $c
}
$icpBins = @(Get-ChildItem "$env:SystemRoot\System32\DriverStore\FileRepository" -Recurse -File -Include 'CAMERA_ICP*.elf' -ErrorAction SilentlyContinue)
Add-Line ("  DriverStore CAMERA_ICP ELF count: {0}" -f $icpBins.Count)

# 3. NFC (nq@28 on i2c1) & Hall Lid Pin Check
Add-Line "`n[3] NFC (nq@28 on i2c1) & Pin-Mux Safety" 'Yellow'
$nfcDevs = @($allPnp | Where-Object { $_.Class -eq 'Proximity' -or $_.FriendlyName -like '*NFC*' -or $_.InstanceId -like '*NXP*' })
if ($nfcDevs.Count -eq 0) {
  Add-Line "  [INFO] No Proximity/NFC PnP device enumerated (expected on non-NFC Xiaomi Pad 6 SKUs; note GPIO 110 is Hall lid on pipa)." 'DarkGray'
} else {
  foreach ($n in $nfcDevs) {
    $c = if ($n.Status -eq 'OK') { 'Green' } else { 'DarkYellow' }
    Add-Line ("  [{0}] NFC: {1} | {2} (Problem={3})" -f $n.Status, $n.FriendlyName, $n.InstanceId, $n.Problem) $c
  }
}
$hallDevs = @($allPnp | Where-Object { $_.InstanceId -like '*PIPA0C0D*' })
foreach ($h in $hallDevs) {
  $c = if ($h.Status -eq 'OK') { 'Green' } else { 'DarkYellow' }
  Add-Line ("  [{0}] Hall Lid (GPIO 110): {1} (Problem={2})" -f $h.Status, $h.FriendlyName, $h.Problem) $c
}

$lines | Set-Content -Encoding UTF8 $OutFile
Add-Line "`nSaved verification report to $OutFile" 'Green'
'@

function Fail([string]$Message) { throw $Message }

function Mount-OfflineHive([string]$HiveName, [string]$HivePath) {
  if ($script:LoadedHives.ContainsKey($HiveName)) { return }
  if (-not (Test-Path $HivePath)) { Fail "Registry hive missing: $HivePath" }
  & reg.exe query "HKLM\$HiveName" >$null 2>&1
  if ($LASTEXITCODE -eq 0) {
    [gc]::Collect(); [gc]::WaitForPendingFinalizers(); Start-Sleep 1
    & reg.exe unload "HKLM\$HiveName" >$null 2>&1
  }
  & reg.exe load "HKLM\$HiveName" $HivePath | Out-Null
  if ($LASTEXITCODE -ne 0) { Fail "reg load HKLM\$HiveName failed (exit $LASTEXITCODE)" }
  $script:LoadedHives[$HiveName] = $true
}

function Dismount-OfflineHive([string]$HiveName) {
  if (-not $script:LoadedHives.ContainsKey($HiveName)) { return }
  [gc]::Collect(); [gc]::WaitForPendingFinalizers(); Start-Sleep 2
  & reg.exe unload "HKLM\$HiveName" | Out-Null
  if ($LASTEXITCODE -eq 0) {
    $script:LoadedHives.Remove($HiveName)
  } else {
    Write-Host "WARNING: reg unload HKLM\$HiveName returned $LASTEXITCODE" -ForegroundColor Yellow
  }
}

function Dismount-AllHives {
  foreach ($h in @($script:LoadedHives.Keys)) { Dismount-OfflineHive $h }
}

function Find-KonaBspRoot {
  $cands = @()
  if ($KonaBspDir) { $cands += $KonaBspDir }
  $cands += @(
    (Join-Path $woaRoot 'kona_bsp'),
    (Join-Path $repoRoot 'kona_bsp'),
    (Join-Path $root 'kona_bsp')
  )
  foreach ($c in $cands) {
    if ($c -and (Test-Path (Join-Path $c 'Drivers') -PathType Container)) {
      return (Resolve-Path $c).Path
    }
  }
  return ''
}

function Invoke-DismAddDriver([string]$ImageRoot, [string]$InfPath, [string]$Label) {
  Write-Host "Staging driver [$Label]: $InfPath" -ForegroundColor Cyan
  & dism.exe /English /Image:$ImageRoot /Add-Driver /Driver:$InfPath /ForceUnsigned
  if ($LASTEXITCODE -ne 0) {
    Fail "DISM /Add-Driver failed for $Label ($InfPath) with exit code $LASTEXITCODE"
  }
}

function Set-AcpiDevicesReinstall([string[]]$HardwareIds) {
  $enumRoot = 'HKLM:\PIPA_SYS\ControlSet001\Enum\ACPI'
  if (-not (Test-Path $enumRoot)) { return }
  foreach ($devKey in (Get-ChildItem $enumRoot -ErrorAction SilentlyContinue)) {
    $matched = $false
    foreach ($hid in $HardwareIds) {
      if ($devKey.PSChildName -like "*$hid*") { $matched = $true; break }
    }
    if (-not $matched) { continue }
    foreach ($inst in (Get-ChildItem $devKey.PSPath -ErrorAction SilentlyContinue)) {
      $existing = (Get-ItemProperty -Path $inst.PSPath -Name ConfigFlags -ErrorAction SilentlyContinue).ConfigFlags
      $newFlags = if ($null -ne $existing) { ([int]$existing -bor 0x20) } else { 0x20 }
      $regPath = "HKLM\PIPA_SYS\ControlSet001\Enum\ACPI\$($devKey.PSChildName)\$($inst.PSChildName)"
      & reg.exe add $regPath /v ConfigFlags /t REG_DWORD /d $newFlags /f >$null 2>&1
    }
  }
}

function Install-VerifyScripts([string]$WinDriveLetter) {
  $checkDir = "${WinDriveLetter}:\woa_pipa_check"
  New-Item -ItemType Directory -Force $checkDir | Out-Null
  Set-Content -Encoding UTF8 (Join-Path $checkDir 'verify_ftpm_cam_nfc.ps1') $VERIFY_P17_PS1
  $cmdBody = "@echo off`r`npowershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\woa_pipa_check\verify_ftpm_cam_nfc.ps1 -OutFile C:\woa_pipa_check\ftpm_cam_nfc_report.txt`r`n"
  Set-Content -Encoding ASCII (Join-Path $checkDir 'verify_ftpm_cam_nfc.cmd') $cmdBody
  Write-Host "Installed C:\woa_pipa_check\verify_ftpm_cam_nfc.ps1 + .cmd" -ForegroundColor Green
}

if ($Mode -eq 'VerifyOnline') {
  try {
    $reportPath = Join-Path $logsDir "ftpm_cam_nfc_online_$stamp.txt"
    $tmpScript = Join-Path $logsDir 'verify_ftpm_cam_nfc_tmp.ps1'
    Set-Content -Encoding UTF8 $tmpScript $VERIFY_P17_PS1
    & $tmpScript -OutFile $reportPath
    Remove-Item $tmpScript -Force -ErrorAction SilentlyContinue
  } finally {
    if ($transcriptStarted) { try { Stop-Transcript | Out-Null } catch {} }
  }
  if (-not $NoPause) { Read-Host 'Press Enter to close' }
  exit 0
}

$diskLib = Join-Path $root 'pipa_disk_lib.ps1'
if (-not (Test-Path $diskLib)) { Fail "Missing shared disk library: $diskLib" }
. $diskLib

try {
  $pipaDisk = Find-PipaDisk
  if (-not $pipaDisk) {
    Fail 'Tablet disk not found as 4K-sector pipa GPT (is UEFI Mass Storage active?). Never initialize.'
  }
  $parts = Resolve-PipaPartitions -PipaDisk $pipaDisk -RequireWin
  $winPart = $parts.WinPartition
  $script:WinDiskNumber = $pipaDisk.DiskNumber
  $script:WinPartNumber = [int]$winPart.PartitionNumber

  $mountInfo = Mount-PipaPartitionAccessPath -DiskNumber $pipaDisk.DiskNumber -Partition $winPart -PreferredLetters @('W', 'V', 'U', 'R', 'Q', 'P')
  $W = $mountInfo.DriveLetter
  $script:WinDrive = $W
  $script:AddedAccessPath = $mountInfo.AddedByScript

  $cfg = "${W}:\Windows\System32\config"
  if (-not (Test-Path "$cfg\SYSTEM")) { Fail "Windows SYSTEM hive not found on ${W}:" }

  if ($Mode -ne 'Dump' -and -not $SkipSnapshot) {
    $bk = Join-Path $root "config_snapshot_p17_$stamp"
    New-Item -ItemType Directory -Force $bk | Out-Null
    & robocopy.exe $cfg $bk /MIR /B /R:1 /W:1 /NFL /NDL /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { Fail "robocopy registry snapshot failed (exit $LASTEXITCODE)" }
    Write-Host "Snapshot: $bk" -ForegroundColor Cyan
  }

  if ($Mode -eq 'Dump') {
    Install-VerifyScripts $W
    $srcReport = "${W}:\woa_pipa_check\ftpm_cam_nfc_report.txt"
    if (Test-Path $srcReport) {
      $dstReport = Join-Path $logsDir "ftpm_cam_nfc_report_$stamp.txt"
      Copy-Item $srcReport $dstReport -Force
      Get-Content $dstReport | ForEach-Object { Write-Host $_ }
    } else {
      Write-Host 'No ftpm_cam_nfc_report.txt yet; boot Windows and run C:\woa_pipa_check\verify_ftpm_cam_nfc.cmd.' -ForegroundColor Yellow
    }
  } else {
    $konaRoot = Find-KonaBspRoot
    if (-not $konaRoot) { Fail 'kona_bsp directory not found. Pass -KonaBspDir <path>.' }

    $reinstallIds = @()
    if ($Mode -in @('StageFtpm', 'StageAll')) {
      $ftpmRelInfs = @(
        'Drivers\SOC\System\SCM\qcscm8250.inf',
        'Drivers\SOC\TrEE\QcTrEE8250.inf',
        'Drivers\SOC\Buses\GLINK\qcglink8250.inf',
        'Drivers\Subsystems\CombinedSubsystem\qcsubsys8250.inf'
      )
      if ($IncludeSpss) {
        $ftpmRelInfs += 'Drivers\SecurityProcessor\qcsp8250.inf'
      } else {
        Write-Host 'INFO: Skipping qcsp8250.inf (SPU/SPSS) by default; pass -IncludeSpss when Xiaomi-signed SPSS firmware is matched.' -ForegroundColor DarkYellow
      }
      foreach ($rel in $ftpmRelInfs) {
        $inf = Join-Path $konaRoot $rel
        if (-not (Test-Path $inf)) { Fail "Missing Kona fTPM/Security INF: $inf" }
        Invoke-DismAddDriver "${W}:\" $inf $rel
      }
      $reinstallIds += @('QCOM250C', 'QCOM2532', 'QCOM2599', 'QCOM2592')
    }

    if ($Mode -in @('StageCamera', 'StageAll')) {
      Write-Host 'NOTE: Kona Camera ISP ships Qualcomm-signed CAMERA_ICP_AAAAAA.elf; retail pipa requires Xiaomi-signed CAMERA_ICP.elf (see docs/FTPM_CAMERA_NFC_GUIDE.md).' -ForegroundColor Yellow
      $camRelInfs = @(
        'Drivers\Camera\Platform\qccamplatform8250.inf',
        'Drivers\Camera\MIPICSI\qccammipicsi8250.inf',
        'Drivers\Camera\ISP\qccamisp8250.inf',
        'Drivers\Camera\AVStream\qccamavs8250.inf',
        'Drivers\Camera\JPEGEncoder\qccamjpege8250.inf',
        'Drivers\Camera\RearSensor\qccamrearsensor8250.inf',
        'Drivers\Camera\FrontSensor\qccamfrontsensor8250.inf',
        'Drivers\Camera\Flash\qccamflash8250.inf',
        'Extensions\Camera\RearSensor\qccamrearsensor_extension8250.inf',
        'Extensions\Camera\FrontSensor\qccamfrontsensor_extension8250.inf'
      )
      foreach ($rel in $camRelInfs) {
        $inf = Join-Path $konaRoot $rel
        if (Test-Path $inf) {
          Invoke-DismAddDriver "${W}:\" $inf $rel
        }
      }
      $reinstallIds += @('QCOM2528')
    }

    Install-VerifyScripts $W

    Mount-OfflineHive 'PIPA_SYS' "$cfg\SYSTEM"
    if (-not $AllowBitLockerAutoEncrypt) {
      & reg.exe add 'HKLM\PIPA_SYS\ControlSet001\Control\BitLocker' /v PreventDeviceEncryption /t REG_DWORD /d 1 /f | Out-Null
    }
    if ($reinstallIds.Count -gt 0) {
      Set-AcpiDevicesReinstall $reinstallIds
    }
    Dismount-OfflineHive 'PIPA_SYS'
  }

  Write-Host "`nPHASE 17 FTPM / CAMERA / NFC ($Mode) DONE." -ForegroundColor Green
}
finally {
  Dismount-AllHives
  if ($script:WinDiskNumber -ge 0 -and $script:WinPartNumber -ge 0) {
    Dismount-PipaPartitionAccessPath -DiskNumber $script:WinDiskNumber -PartitionNumber $script:WinPartNumber -DriveLetter $script:WinDrive -AddedByScript $script:AddedAccessPath
  }
  if ($transcriptStarted) { try { Stop-Transcript | Out-Null } catch {} }
}

if (-not $NoPause) { Read-Host 'Press Enter to close' }

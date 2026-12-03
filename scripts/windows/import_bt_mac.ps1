# Import Xiaomi Pad 6 (pipa) Factory Bluetooth BD_ADDR for pipapwr.sys
#
# Reads the tablet's real factory Bluetooth MAC from Android's persist partition
# (persist/bluetooth/.bt_nv.bin or bt_nv.bin) OR an explicit -MacAddress string,
# validates it, and installs it for pipapwr.sys via:
#   - \Windows\System32\drivers\bt_nv.bin (staged file read directly by pipapwr.sys)
#   - and/or Services\pipapwr\Parameters (BdAddrLo / BdAddrHi REG_DWORD)
#
# Supports both:
#   - Live Windows on the tablet (omit -WinRoot)
#   - Offline Windows image mounted in UEFI Mass Storage mode (-WinRoot E:\)
#
# Examples:
#   .\import_bt_mac.ps1 -BtNvPath D:\bluetooth\.bt_nv.bin
#   .\import_bt_mac.ps1 -MacAddress "AA:BB:CC:DD:EE:FF"
#   .\import_bt_mac.ps1 -BtNvPath .\bt_nv.bin -WinRoot E:\ -WriteRegistry
param(
  [string]$BtNvPath = '',
  [string]$MacAddress = '',
  [string]$WinRoot = '',
  [switch]$WriteRegistry,
  [switch]$StageFileOnly,
  [switch]$DryRun
)

$ErrorActionPreference = 'Stop'

function Test-ValidBdAddr([byte[]]$leBytes) {
  if ($null -eq $leBytes -or $leBytes.Length -ne 6) { return $false }
  $allZero = $true
  $allFf   = $true
  foreach ($b in $leBytes) {
    if ($b -ne 0x00) { $allZero = $false }
    if ($b -ne 0xFF) { $allFf   = $false }
  }
  return (-not $allZero -and -not $allFf)
}

function Format-BdAddr([byte[]]$leBytes) {
  return ('{0:X2}:{1:X2}:{2:X2}:{3:X2}:{4:X2}:{5:X2}' -f `
    $leBytes[5], $leBytes[4], $leBytes[3], $leBytes[2], $leBytes[1], $leBytes[0])
}

function Parse-MacString([string]$text) {
  $hex = ($text -replace '[^0-9A-Fa-f]', '').ToUpperInvariant()
  if ($hex.Length -ne 12) {
    throw "Invalid MAC address '$text' (expected 12 hex digits, e.g. AA:BB:CC:DD:EE:FF)."
  }
  $le = New-Object byte[] 6
  for ($i = 0; $i -lt 6; $i++) {
    # Human MAC string is MSB-first; HCI / Qualcomm NV / pipapwr bdaddr[0..5] is LSB-first
    $le[5 - $i] = [Convert]::ToByte($hex.Substring($i * 2, 2), 16)
  }
  if (-not (Test-ValidBdAddr $le)) {
    throw "MAC address '$text' is all-zeros or all-FFs and cannot be used."
  }
  return $le
}

function Parse-BtNvFile([string]$path) {
  if (-not (Test-Path -LiteralPath $path)) {
    throw "File not found: $path"
  }
  $raw = [System.IO.File]::ReadAllBytes($path)
  if ($raw.Length -lt 6) {
    throw "File '$path' is too small ($($raw.Length) bytes)."
  }

  # 1. Qualcomm Android persist/bluetooth/.bt_nv.bin TLV format:
  #    [tag(1), present(1), len(1), value(len)], tag=0x01 (NV_BD_ADDR_I), present=0x01, len=0x06
  $idx = 0
  while ($idx + 3 -le $raw.Length) {
    $tag     = $raw[$idx]
    $present = $raw[$idx + 1]
    $tlen    = $raw[$idx + 2]
    if ($tlen -eq 0 -or ($idx + 3 + $tlen) -gt $raw.Length) { break }
    if ($tag -eq 0x01 -and $present -eq 0x01 -and $tlen -eq 6) {
      $cand = New-Object byte[] 6
      [Array]::Copy($raw, $idx + 3, $cand, 0, 6)
      if (Test-ValidBdAddr $cand) {
        return @{ Bytes = $cand; Format = 'Qualcomm bt_nv.bin TLV' }
      }
    }
    $idx += 3 + $tlen
  }

  # 2. Exact 6-byte raw LE binary
  if ($raw.Length -eq 6 -and (Test-ValidBdAddr $raw)) {
    return @{ Bytes = $raw; Format = 'Raw 6-byte LE binary' }
  }

  # 3. ASCII text file
  $txt = [System.Text.Encoding]::ASCII.GetString($raw).Trim()
  $cand2 = Parse-MacString $txt
  return @{ Bytes = $cand2; Format = 'ASCII text' }
}

if (-not $BtNvPath -and -not $MacAddress) {
  throw 'Specify either -BtNvPath <path to .bt_nv.bin / bt_nv.bin> or -MacAddress "AA:BB:CC:DD:EE:FF".'
}

[byte[]]$bdLe = $null
$srcDesc = ''
if ($BtNvPath) {
  $parsed = Parse-BtNvFile $BtNvPath
  $bdLe = $parsed.Bytes
  $srcDesc = "$BtNvPath ($($parsed.Format))"
} else {
  $bdLe = Parse-MacString $MacAddress
  $srcDesc = "CLI -MacAddress"
}

$macFormatted = Format-BdAddr $bdLe
[uint32]$bdLo = [BitConverter]::ToUInt32($bdLe, 0)
[uint32]$bdHi = ([uint32]$bdLe[4]) -bor (([uint32]$bdLe[5]) -shl 8)

Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  PIPA BLUETOOTH FACTORY BD_ADDR IMPORTER (pipapwr)' -ForegroundColor Cyan
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host ("Source   : {0}" -f $srcDesc) -ForegroundColor Gray
Write-Host ("BD_ADDR  : {0}" -f $macFormatted) -ForegroundColor Green
Write-Host ("BdAddrLo : 0x{0:X8} | BdAddrHi : 0x{1:X8}" -f $bdLo, $bdHi) -ForegroundColor Gray

# Build canonical 9-byte Qualcomm bt_nv.bin TLV: [0x01, 0x01, 0x06, bdLe[0..5]]
$nvOut = New-Object byte[] 9
$nvOut[0] = 0x01
$nvOut[1] = 0x01
$nvOut[2] = 0x06
[Array]::Copy($bdLe, 0, $nvOut, 3, 6)

$isOffline = -not [string]::IsNullOrWhiteSpace($WinRoot)
$targetWinDir = if ($isOffline) {
  Join-Path ($WinRoot.TrimEnd('\')) 'Windows'
} else {
  $env:SystemRoot
}
$targetFile = Join-Path $targetWinDir 'System32\drivers\bt_nv.bin'

Write-Host ("Target   : {0} ({1})" -f $targetFile, $(if ($isOffline) { 'OFFLINE' } else { 'ONLINE' })) -ForegroundColor Gray

if ($DryRun) {
  Write-Host '[DRY-RUN] No files or registry keys were modified.' -ForegroundColor Yellow
  exit 0
}

# 1. Stage \Windows\System32\drivers\bt_nv.bin
$parentDir = Split-Path -Parent $targetFile
if (-not (Test-Path -LiteralPath $parentDir)) {
  throw "Target drivers directory does not exist: $parentDir"
}
[System.IO.File]::WriteAllBytes($targetFile, $nvOut)
Write-Host ("[OK] Staged factory BD_ADDR to {0} (9-byte Qualcomm TLV)." -f $targetFile) -ForegroundColor Green

# 2. Optionally also write Services\pipapwr\Parameters BdAddrLo / BdAddrHi
if ($WriteRegistry -and -not $StageFileOnly) {
  if ($isOffline) {
    $sysHive = Join-Path $targetWinDir 'System32\config\SYSTEM'
    if (-not (Test-Path -LiteralPath $sysHive)) {
      throw "Offline SYSTEM hive not found: $sysHive"
    }
    $mountKey = 'HKLM\PIPA_OFFLINE_SYS_BT'
    Write-Host ("Loading offline SYSTEM hive: {0}" -f $sysHive) -ForegroundColor Gray
    & reg.exe load $mountKey $sysHive | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg load failed (exit $LASTEXITCODE). Run elevated as Administrator." }
    try {
      $paramKey = "$mountKey\ControlSet001\Services\pipapwr\Parameters"
      & reg.exe add $paramKey /v BdAddrLo /t REG_DWORD /d $bdLo /f | Out-Null
      & reg.exe add $paramKey /v BdAddrHi /t REG_DWORD /d $bdHi /f | Out-Null
      Write-Host ("[OK] Wrote offline registry BdAddrLo/BdAddrHi to {0}" -f $paramKey) -ForegroundColor Green
    } finally {
      [GC]::Collect()
      [GC]::WaitForPendingFinalizers()
      & reg.exe unload $mountKey | Out-Null
    }
  } else {
    $regPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\pipapwr\Parameters'
    if (-not (Test-Path $regPath)) {
      New-Item -Path $regPath -Force | Out-Null
    }
    New-ItemProperty -Path $regPath -Name 'BdAddrLo' -PropertyType DWord -Value $bdLo -Force | Out-Null
    New-ItemProperty -Path $regPath -Name 'BdAddrHi' -PropertyType DWord -Value $bdHi -Force | Out-Null
    Write-Host ("[OK] Wrote online registry BdAddrLo/BdAddrHi to {0}" -f $regPath) -ForegroundColor Green
  }
}

Write-Host "`nDone! Reboot Windows (or disable/re-enable ACPI\PIPA6390) for pipapwr.sys to apply the factory BD_ADDR." -ForegroundColor Cyan

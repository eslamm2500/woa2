# Phase 16: Offline staging and online verification for SM8250-AC SoC, All 8 CPU Cores,
# Hexagon 698 CDSP (AI / FastRPC), Venus Hardware Video (H.264/HEVC/VP9), and Crypto/Thermal/SMMU
# on Xiaomi Pad 6 (pipa).
#
# Offline modes (StageAll, CdspOnly, SocOnly, Dump) run on the host Windows PC while the tablet
# is in UEFI Mass Storage mode (using pipa_disk_lib.ps1 for 4K-sector GPT discovery and safe hive ops).
# Online mode (VerifyOnline) runs directly on the booted Xiaomi Pad 6 in Windows 11 ARM64.
param(
  [ValidateSet('StageAll', 'CdspOnly', 'SocOnly', 'VerifyOnline', 'Dump')]
  [string]$Mode = 'StageAll',
  [ValidateSet(0, 1)]
  [int]$EnableCpuDvfs = 1,
  [ValidateSet(0, 1)]
  [int]$EnableQmpLoadState = 1,
  [switch]$IncludeSlpi,
  [switch]$IncludeSpss,
  [switch]$SyncVenusToGpu,
  [string]$WorkspaceRoot = '',
  [string]$StagedDriversDir = '',
  [string]$DriverDir = '',
  [string]$CertCer = '',
  [string]$CertPfx = '',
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
  Start-Transcript -Path (Join-Path $logsDir "phase16_${Mode}_$stamp.log") -Force | Out-Null
  $transcriptStarted = $true
} catch {
  Write-Host "WARNING: Could not start transcript: $_" -ForegroundColor Yellow
}

$script:LoadedHives = @{}
$script:WinDrive = ''
$script:WinDiskNumber = -1
$script:WinPartNumber = -1
$script:AddedAccessPath = $false

# Embedded online verification script (also deployed to C:\woa_pipa_check\verify_soc_ai_video.ps1)
$VERIFY_ONLINE_PS1 = @'
param(
  [string]$OutFile = 'C:\woa_pipa_check\soc_ai_video_report.txt'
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
Add-Line "Xiaomi Pad 6 (pipa / SM8250-AC) SoC / CPU / CDSP AI / Venus Video Check" 'Cyan'
Add-Line "Timestamp: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')" 'Cyan'
Add-Line "======================================================================" 'Cyan'

# 1. All 8 CPU Cores & SM8250-AC 3-Cluster Scaling (4x Silver + 3x Gold + 1x Prime 3.19 GHz)
Add-Line "`n[1] CPU Cores & EPSS 3-Cluster Frequency Scaling" 'Yellow'
$procs = @(Get-CimInstance Win32_Processor -ErrorAction SilentlyContinue)
$totalCores = ($procs | Measure-Object -Property NumberOfCores -Sum).Sum
$totalLogical = ($procs | Measure-Object -Property NumberOfLogicalProcessors -Sum).Sum
foreach ($p in $procs) {
  Add-Line ("  CPU: {0} | Cores={1} Logical={2} MaxClock={3} MHz CurrentClock={4} MHz" -f $p.Name, $p.NumberOfCores, $p.NumberOfLogicalProcessors, $p.MaxClockSpeed, $p.CurrentClockSpeed)
}
$acpiCpus = @(Get-PnpDevice -Class Processor -ErrorAction SilentlyContinue)
$okCpus = @($acpiCpus | Where-Object { $_.Status -eq 'OK' })
if ($totalLogical -ge 8 -and $okCpus.Count -ge 8) {
  Add-Line ("  [PASS] All 8 CPU cores online (Logical={0}, PnP OK={1}/8)" -f $totalLogical, $okCpus.Count) 'Green'
} else {
  Add-Line ("  [WARN] Expected 8 CPU cores online, got Logical={0}, PnP OK={1}" -f $totalLogical, $okCpus.Count) 'Red'
}
try {
  $perfSamples = Get-Counter '\Processor Information(0,*)\Processor Frequency' -ErrorAction Stop
  foreach ($s in $perfSamples.CounterSamples) {
    if ($s.InstanceName -notmatch '_Total') {
      Add-Line ("  Core {0}: {1} MHz" -f $s.InstanceName, [int]$s.CookedValue)
    }
  }
} catch {
  Add-Line "  [INFO] Processor Frequency perf counter unavailable: $($_.Exception.Message)" 'DarkYellow'
}

# 2. Hexagon 698 CDSP / AI Engine & FastRPC
Add-Line "`n[2] Hexagon 698 CDSP (AI Engine) & FastRPC" 'Yellow'
$cdspIds = @(
  @{ Pattern = '*QCOM2523*'; Label = 'CDSP (Hexagon 698 / qcsubsys)' },
  @{ Pattern = '*QCOM2560*'; Label = 'FastRPC (qcadsprpc / libcdsprpc)' },
  @{ Pattern = '*QCOM258A*'; Label = 'FastRPC Daemon (qcadsprpcd)' },
  @{ Pattern = '*QCOM251B*'; Label = 'PIL Loader (qcPILC)' },
  @{ Pattern = '*QCOM2520*'; Label = 'Service Manager (qcsubsys)' },
  @{ Pattern = '*QCOM2522*'; Label = 'Subsystem Dependency (SSDD)' }
)
$allPnp = @(Get-PnpDevice -ErrorAction SilentlyContinue)
foreach ($item in $cdspIds) {
  $hits = @($allPnp | Where-Object { $_.InstanceId -like $item.Pattern })
  if ($hits.Count -eq 0) {
    Add-Line ("  [MISS] {0} ({1}): not enumerated in PnP" -f $item.Label, $item.Pattern) 'Red'
  } else {
    foreach ($h in $hits) {
      $c = if ($h.Status -eq 'OK') { 'Green' } else { 'Red' }
      Add-Line ("  [{0}] {1}: {2} | {3} (Problem={4})" -f $h.Status, $item.Label, $h.FriendlyName, $h.InstanceId, $h.Problem) $c
    }
  }
}
foreach ($svcName in @('qcsubsys', 'qcadsprpc', 'qcadsprpcd', 'qcPILC')) {
  $svc = Get-Service -Name $svcName -ErrorAction SilentlyContinue
  if ($svc) {
    Add-Line ("  Service {0}: Status={1} StartType={2}" -f $svc.Name, $svc.Status, $svc.StartType)
  } else {
    Add-Line ("  Service {0}: NOT INSTALLED" -f $svcName) 'DarkYellow'
  }
}
$cdspBins = @(Get-ChildItem "$env:SystemRoot\System32\DriverStore\FileRepository" -Recurse -File -Include 'qccdsp8250.mbn','libcdsprpc.dll','fastrpc_shell_3' -ErrorAction SilentlyContinue)
Add-Line ("  DriverStore CDSP/FastRPC artifacts found: {0}" -f $cdspBins.Count)
foreach ($b in $cdspBins) {
  Add-Line ("    {0} ({1} bytes)" -f $b.FullName, $b.Length)
}

# 3. Venus Hardware Video Decode / Encode (H.264 / HEVC / VP9)
Add-Line "`n[3] Venus Hardware Video Decode / Encode (qcvss8250.mbn + MFTs)" 'Yellow'
$gpuHits = @($allPnp | Where-Object { $_.InstanceId -like '*QCOM253A*' })
foreach ($g in $gpuHits) {
  $c = if ($g.Status -eq 'OK') { 'Green' } else { 'Red' }
  Add-Line ("  [{0}] GPU0/Venus host: {1} | {2} (Problem={3})" -f $g.Status, $g.FriendlyName, $g.InstanceId, $g.Problem) $c
}
$vssBins = @(Get-ChildItem "$env:SystemRoot\System32\DriverStore\FileRepository" -Recurse -File -Include 'qcvss8250.mbn','qcvidenc*.dll' -ErrorAction SilentlyContinue)
Add-Line ("  DriverStore Venus/Video MFT files found: {0}" -f $vssBins.Count)
foreach ($v in $vssBins) {
  Add-Line ("    {0} ({1} bytes)" -f $v.Name, $v.Length)
}
$mftRegPaths = @(
  'HKLM:\SOFTWARE\Classes\MediaFoundation\Transforms\Categories\{d6c02d4b-6833-45b4-971a-05a4b04bab91}',
  'HKLM:\SOFTWARE\Classes\MediaFoundation\Transforms\Categories\{f79eac7d-e545-4387-bdee-d647d7bde42a}'
)
$mftCount = 0
foreach ($mp in $mftRegPaths) {
  if (Test-Path $mp) {
    $subs = @(Get-ChildItem $mp -ErrorAction SilentlyContinue)
    $mftCount += $subs.Count
  }
}
Add-Line ("  Registered Video Decoder/Encoder MFT category entries: {0}" -f $mftCount)

# 4. Core SoC Blocks (PEP, SCM, TrEE/Crypto, SMMU, IOMMU, LLCC, GLINK, Thermal/ADC, BCL, SLPI, SPSS)
Add-Line "`n[4] Core SoC Blocks (PEP, Crypto/TrEE, SCM, SMMU, Thermal, BCL, IPC)" 'Yellow'
$socChecks = @(
  @{ Pattern = '*QCOM2519*'; Label = 'PEP (qcpep8250)' },
  @{ Pattern = '*QCOM250C*'; Label = 'SCM (TrustZone SMC)' },
  @{ Pattern = '*QCOM2532*'; Label = 'TrEE / Crypto / HDCP (QcTrEE8250)' },
  @{ Pattern = '*QCOM2557*'; Label = 'SMMU (qcsmmu8250)' },
  @{ Pattern = '*QCOM251A*'; Label = 'GLINK IPC (qcglink8250)' },
  @{ Pattern = '*QCOM2524*'; Label = 'ResetProtectionEnabler (qcrpen8250)' },
  @{ Pattern = '*QCOM2521*'; Label = 'SLPI / Sensors DSP (SCSS)' },
  @{ Pattern = '*QCOM2599*'; Label = 'SPSS (Secure Processor)' }
)
foreach ($sc in $socChecks) {
  $hits = @($allPnp | Where-Object { $_.InstanceId -like $sc.Pattern })
  if ($hits.Count -eq 0) {
    Add-Line ("  [INFO] {0} ({1}): not present" -f $sc.Label, $sc.Pattern) 'DarkGray'
  } else {
    foreach ($h in $hits) {
      $c = if ($h.Status -eq 'OK') { 'Green' } else { 'DarkYellow' }
      Add-Line ("  [{0}] {1}: {2} (Problem={3})" -f $h.Status, $sc.Label, $h.FriendlyName, $h.Problem) $c
    }
  }
}
foreach ($k in @('HKLM:\SYSTEM\CurrentControlSet\Services\qcpep\Parameters', 'HKLM:\SYSTEM\CurrentControlSet\Services\qcpep_8480\Parameters')) {
  if (Test-Path $k) {
    $props = Get-ItemProperty $k -ErrorAction SilentlyContinue
    Add-Line ("  PEP Reg {0}: EnableCpuDvfs={1} EnableQmpLoadState={2}" -f $k, $props.EnableCpuDvfs, $props.EnableQmpLoadState)
  }
}

$lines | Set-Content -Encoding UTF8 $OutFile
Add-Line "`nSaved verification report to $OutFile" 'Green'
'@

function Fail([string]$Message) {
  throw $Message
}

function Mount-OfflineHive([string]$HiveName, [string]$HivePath) {
  if ($script:LoadedHives.ContainsKey($HiveName)) { return }
  if (-not (Test-Path $HivePath)) { Fail "Registry hive missing: $HivePath" }
  & reg.exe query "HKLM\$HiveName" >$null 2>&1
  if ($LASTEXITCODE -eq 0) {
    [gc]::Collect()
    [gc]::WaitForPendingFinalizers()
    Start-Sleep 1
    & reg.exe unload "HKLM\$HiveName" >$null 2>&1
  }
  & reg.exe load "HKLM\$HiveName" $HivePath | Out-Null
  if ($LASTEXITCODE -ne 0) { Fail "reg load HKLM\$HiveName failed (exit $LASTEXITCODE)" }
  $script:LoadedHives[$HiveName] = $true
}

function Dismount-OfflineHive([string]$HiveName) {
  if (-not $script:LoadedHives.ContainsKey($HiveName)) { return }
  [gc]::Collect()
  [gc]::WaitForPendingFinalizers()
  Start-Sleep 2
  & reg.exe unload "HKLM\$HiveName" | Out-Null
  if ($LASTEXITCODE -ne 0) {
    Start-Sleep 2
    [gc]::Collect()
    [gc]::WaitForPendingFinalizers()
    & reg.exe unload "HKLM\$HiveName" | Out-Null
  }
  if ($LASTEXITCODE -eq 0) {
    $script:LoadedHives.Remove($HiveName)
  } else {
    Write-Host "WARNING: reg unload HKLM\$HiveName returned $LASTEXITCODE" -ForegroundColor Yellow
  }
}

function Dismount-AllHives {
  foreach ($h in @($script:LoadedHives.Keys)) {
    Dismount-OfflineHive $h
  }
}

function Invoke-RegAddDword([string]$KeyPath, [string]$ValueName, [int]$ValueData) {
  & reg.exe add $KeyPath /v $ValueName /t REG_DWORD /d $ValueData /f | Out-Null
  if ($LASTEXITCODE -ne 0) { Fail "reg add failed on $KeyPath\$ValueName (exit $LASTEXITCODE)" }
}

function Invoke-RegAddSz([string]$KeyPath, [string]$ValueName, [string]$ValueData) {
  & reg.exe add $KeyPath /v $ValueName /t REG_SZ /d $ValueData /f | Out-Null
  if ($LASTEXITCODE -ne 0) { Fail "reg add failed on $KeyPath\$ValueName (exit $LASTEXITCODE)" }
}

function Find-FirstExistingDir([string[]]$Candidates) {
  foreach ($c in $Candidates) {
    if ($c -and (Test-Path $c -PathType Container)) {
      return (Resolve-Path $c).Path
    }
  }
  return ''
}

function Find-FirstExistingFile([string[]]$Candidates) {
  foreach ($c in $Candidates) {
    if ($c -and (Test-Path $c -PathType Leaf)) {
      return (Resolve-Path $c).Path
    }
  }
  return ''
}

function Find-StagedSubDir([string]$SubName) {
  $cands = @()
  if ($StagedDriversDir) {
    $cands += (Join-Path $StagedDriversDir $SubName)
  }
  $cands += @(
    (Join-Path $woaRoot "staged_drivers\$SubName"),
    (Join-Path $root "staged_drivers\$SubName"),
    (Join-Path $repoRoot "..\staged_drivers\$SubName")
  )
  return (Find-FirstExistingDir $cands)
}

function Find-DriverArtifactDir([string]$PkgName) {
  $cands = @()
  if ($DriverDir) {
    $cands += (Join-Path $DriverDir $PkgName)
    $cands += (Join-Path $DriverDir "pipa-drivers-arm64\$PkgName")
  }
  $cands += @(
    (Join-Path $woaRoot "artifacts\pipa-drivers-arm64\$PkgName"),
    (Join-Path $woaRoot "ci_artifacts\pipa-drivers-arm64\$PkgName"),
    (Join-Path $repoRoot "artifacts\pipa-drivers-arm64\$PkgName"),
    (Join-Path $repoRoot "ci_artifacts\pipa-drivers-arm64\$PkgName"),
    (Join-Path $woaRoot "pipa-drivers-arm64\$PkgName"),
    (Join-Path $root "pipa-drivers-arm64\$PkgName")
  )
  return (Find-FirstExistingDir $cands)
}

function Find-CertPath([string]$Extension, [string]$ExplicitPath) {
  $fileName = "pipa_test_cert.$Extension"
  $cands = @()
  if ($ExplicitPath) { $cands += $ExplicitPath }
  if ($DriverDir) {
    $cands += (Join-Path $DriverDir $fileName)
    $cands += (Join-Path $DriverDir "pipa-drivers-arm64\$fileName")
  }
  $cands += @(
    (Join-Path $woaRoot "artifacts\pipa-drivers-arm64\$fileName"),
    (Join-Path $woaRoot "ci_artifacts\pipa-drivers-arm64\$fileName"),
    (Join-Path $repoRoot "artifacts\pipa-drivers-arm64\$fileName"),
    (Join-Path $repoRoot "ci_artifacts\pipa-drivers-arm64\$fileName"),
    (Join-Path $woaRoot "pipa-drivers-arm64\$fileName"),
    (Join-Path $root "pipa-drivers-arm64\$fileName"),
    (Join-Path $repoRoot $fileName),
    (Join-Path $woaRoot $fileName)
  )
  return (Find-FirstExistingFile $cands)
}

function Import-OfflineCert([string]$CerFile) {
  $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CerFile)
  $thumb = $cert.Thumbprint.ToUpperInvariant()
  $raw = $cert.RawData
  # Build serialized cert store blob (CERT_CERT_PROP_ID = 0x20)
  $ms = New-Object System.IO.MemoryStream
  $bw = New-Object System.IO.BinaryWriter($ms)
  $bw.Write([uint32]0x20)
  $bw.Write([uint32]1)
  $bw.Write([uint32]$raw.Length)
  $bw.Write($raw)
  $bw.Flush()
  $blob = $ms.ToArray()
  $bw.Dispose()
  $ms.Dispose()
  $hex = ($blob | ForEach-Object { '{0:X2}' -f $_ }) -join ''

  foreach ($store in @('ROOT', 'AuthRoot', 'TrustedPublisher')) {
    $regPath = "HKLM\PIPA_SW\Microsoft\SystemCertificates\$store\Certificates\$thumb"
    & reg.exe add $regPath /v Blob /t REG_BINARY /d $hex /f | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "Failed importing cert into offline $store store" }
  }
  Write-Host "Imported pipa_test_cert ($thumb) into offline ROOT/AuthRoot/TrustedPublisher." -ForegroundColor Green
}

function Invoke-DismAddDriver([string]$ImageRoot, [string]$InfPath, [string]$Label) {
  Write-Host "Staging driver [$Label]: $InfPath" -ForegroundColor Cyan
  & dism.exe /English /Image:$ImageRoot /Add-Driver /Driver:$InfPath /ForceUnsigned
  if ($LASTEXITCODE -ne 0) {
    Fail "DISM /Add-Driver failed for $Label ($InfPath) with exit code $LASTEXITCODE"
  }
}

function Test-AndResignCdspExt([string]$StageRoot, [string]$CerPath, [string]$PfxPath) {
  $expectedThumb = (New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CerPath)).Thumbprint.ToUpperInvariant()
  $cdspCat = Join-Path $StageRoot 'cdsp_ext\qcsubsys_ext_cdsp8250.cat'
  $sig = if (Test-Path $cdspCat) { Get-AuthenticodeSignature $cdspCat } else { $null }
  $needResign = (-not $sig -or -not $sig.SignerCertificate -or ($sig.SignerCertificate.Thumbprint.ToUpperInvariant() -ne $expectedThumb))

  if ($needResign -or $SyncVenusToGpu) {
    $resignScript = Join-Path $StageRoot 'resign_cdsp_video_win.ps1'
    if (-not (Test-Path $resignScript)) {
      Fail "Missing $resignScript (re-run scripts/prepare_pipa_cdsp_video_driver.py)."
    }
    if (-not $PfxPath) {
      Fail "qcsubsys_ext_cdsp8250.cat needs re-signing with pipa_test_cert.pfx, but CertPfx was not found. Pass -CertPfx <path> or run resign_cdsp_video_win.ps1 on a WDK host first."
    }
    Write-Host "Re-signing modified CDSP/Video catalogs via $resignScript..." -ForegroundColor Yellow
    $argsList = @{ CertPfx = $PfxPath; StageRoot = $StageRoot }
    if ($SyncVenusToGpu) { $argsList['SyncVenusToQcdx'] = $true }
    & $resignScript @argsList
  } else {
    Write-Host "Verified qcsubsys_ext_cdsp8250.cat already signed with pipa_test_cert ($expectedThumb)." -ForegroundColor Green
  }
}

function Install-VerifyScripts([string]$WinDriveLetter) {
  $checkDir = "${WinDriveLetter}:\woa_pipa_check"
  New-Item -ItemType Directory -Force $checkDir | Out-Null
  $ps1Path = Join-Path $checkDir 'verify_soc_ai_video.ps1'
  Set-Content -Encoding UTF8 $ps1Path $VERIFY_ONLINE_PS1
  $cmdPath = Join-Path $checkDir 'verify_soc_ai_video.cmd'
  $cmdBody = "@echo off`r`npowershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\woa_pipa_check\verify_soc_ai_video.ps1 -OutFile C:\woa_pipa_check\soc_ai_video_report.txt`r`n"
  Set-Content -Encoding ASCII $cmdPath $cmdBody
  Write-Host "Installed C:\woa_pipa_check\verify_soc_ai_video.ps1 + .cmd" -ForegroundColor Green
}

function Set-SocRegistryOffline([int]$CpuDvfsVal, [int]$QmpVal) {
  foreach ($svc in @('qcpep', 'qcpep_8480')) {
    $p = "HKLM\PIPA_SYS\ControlSet001\Services\$svc\Parameters"
    Invoke-RegAddDword $p 'EnableCpuDvfs' $CpuDvfsVal
    Invoke-RegAddDword $p 'EnableQmpLoadState' $QmpVal
  }
  $subsys = 'HKLM\PIPA_SYS\ControlSet001\Services\qcsubsys\Parameters'
  Invoke-RegAddDword $subsys 'CdspRestartEnabled' 0
  Invoke-RegAddDword $subsys 'SpssRestartEnabled' 0

  # CrashControl minidump safety
  $cc = 'HKLM\PIPA_SYS\ControlSet001\Control\CrashControl'
  Invoke-RegAddDword $cc 'CrashDumpEnabled' 3
  Invoke-RegAddDword $cc 'AutoReboot' 1
  Write-Host "Applied offline SoC/PEP/CDSP registry settings (EnableCpuDvfs=$CpuDvfsVal, EnableQmpLoadState=$QmpVal)." -ForegroundColor Green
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

# Handle online verification mode directly on the tablet (no Mass Storage disk required)
if ($Mode -eq 'VerifyOnline') {
  try {
    $reportPath = Join-Path $logsDir "soc_ai_video_online_$stamp.txt"
    $tmpScript = Join-Path $logsDir 'verify_soc_ai_video_tmp.ps1'
    Set-Content -Encoding UTF8 $tmpScript $VERIFY_ONLINE_PS1
    & $tmpScript -OutFile $reportPath
    Remove-Item $tmpScript -Force -ErrorAction SilentlyContinue
  } finally {
    if ($transcriptStarted) { try { Stop-Transcript | Out-Null } catch {} }
  }
  if (-not $NoPause) { Read-Host 'Press Enter to close' }
  exit 0
}

# Offline modes require pipa_disk_lib.ps1
$diskLib = Join-Path $root 'pipa_disk_lib.ps1'
if (-not (Test-Path $diskLib)) {
  Fail "Missing shared disk library: $diskLib"
}
. $diskLib

try {
  $pipaDisk = Find-PipaDisk
  if (-not $pipaDisk) {
    Fail 'Tablet disk not found as 4K-sector pipa GPT (is UEFI Mass Storage active?). Never initialize.'
  }
  Write-Host ("Detected tablet disk {0} ({1}, {2:N2} GiB)" -f $pipaDisk.DiskNumber, $pipaDisk.Variant, ($pipaDisk.Size / [double]1GB)) -ForegroundColor Cyan

  $parts = Resolve-PipaPartitions -PipaDisk $pipaDisk -RequireWin
  $winPart = $parts.WinPartition
  $script:WinDiskNumber = $pipaDisk.DiskNumber
  $script:WinPartNumber = [int]$winPart.PartitionNumber

  $mountInfo = Mount-PipaPartitionAccessPath -DiskNumber $pipaDisk.DiskNumber -Partition $winPart -PreferredLetters @('W', 'V', 'U', 'R', 'Q', 'P')
  $W = $mountInfo.DriveLetter
  $script:WinDrive = $W
  $script:AddedAccessPath = $mountInfo.AddedByScript

  if (-not (Test-Path "${W}:\Windows\System32\config\SYSTEM")) {
    Fail "Windows not found on partition $($script:WinPartNumber) ('$($parts.WinEntry.Name)')"
  }

  $cfg = "${W}:\Windows\System32\config"
  $bk = ''
  if ($Mode -ne 'Dump' -and -not $SkipSnapshot) {
    $bk = Join-Path $root "config_snapshot_p16_$stamp"
    New-Item -ItemType Directory -Force $bk | Out-Null
    & robocopy.exe $cfg $bk /MIR /B /R:1 /W:1 /NFL /NDL /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { Fail "robocopy registry snapshot failed (exit $LASTEXITCODE)" }
    Write-Host "Snapshot: $bk" -ForegroundColor Cyan
    Set-Content (Join-Path $root 'LAST_CONFIG_SNAPSHOT.txt') $bk
  }

  if ($Mode -eq 'Dump') {
    Install-VerifyScripts $W
    Mount-OfflineHive 'PIPA_SYS' "$cfg\SYSTEM"
    Write-Host "`n--- Offline PEP / CDSP / PIL registry ---" -ForegroundColor Cyan
    foreach ($k in @(
      'HKLM\PIPA_SYS\ControlSet001\Services\qcpep\Parameters',
      'HKLM\PIPA_SYS\ControlSet001\Services\qcpep_8480\Parameters',
      'HKLM\PIPA_SYS\ControlSet001\Services\qcsubsys\Parameters'
    )) {
      & reg.exe query $k /s 2>&1 | Select-Object -First 30 | ForEach-Object { Write-Host $_ }
    }
    Dismount-OfflineHive 'PIPA_SYS'

    $srcReport = "${W}:\woa_pipa_check\soc_ai_video_report.txt"
    if (Test-Path $srcReport) {
      $dstReport = Join-Path $logsDir "soc_ai_video_report_$stamp.txt"
      Copy-Item $srcReport $dstReport -Force
      Write-Host "Collected $srcReport -> $dstReport" -ForegroundColor Green
      Get-Content $dstReport | ForEach-Object { Write-Host $_ }
    } else {
      Write-Host 'No soc_ai_video_report.txt found yet; boot Windows to generate it.' -ForegroundColor Yellow
    }
  } else {
    $stageRoot = Find-StagedSubDir 'cdsp_video_pipa'
    if (-not $stageRoot) {
      Fail 'staged_drivers\cdsp_video_pipa not found. Run scripts/prepare_pipa_cdsp_video_driver.py first.'
    }

    $cerPath = Find-CertPath 'cer' $CertCer
    $pfxPath = Find-CertPath 'pfx' $CertPfx
    if (-not $cerPath) {
      Fail 'pipa_test_cert.cer not found. Download CI artifact pipa-drivers-arm64 or pass -CertCer / -DriverDir.'
    }

    $needCdsp = ($Mode -in @('StageAll', 'CdspOnly'))
    $needSoc = ($Mode -in @('StageAll', 'SocOnly'))

    if ($needCdsp) {
      Test-AndResignCdspExt $stageRoot $cerPath $pfxPath
    }

    Mount-OfflineHive 'PIPA_SW' "$cfg\SOFTWARE"
    Import-OfflineCert $cerPath
    Invoke-RegAddSz 'HKLM\PIPA_SW\Microsoft\Windows\CurrentVersion\Run' 'PipaSocAiVideoVerify' 'cmd /c C:\woa_pipa_check\verify_soc_ai_video.cmd'
    Dismount-OfflineHive 'PIPA_SW'

    if ($needSoc) {
      $socRoot = Join-Path $stageRoot 'soc_drivers'
      if (-not (Test-Path $socRoot)) { Fail "Missing $socRoot" }
      $socInfs = @(Get-ChildItem $socRoot -Recurse -File -Filter '*.inf' | Sort-Object FullName)
      foreach ($inf in $socInfs) {
        if (-not $IncludeSpss -and ($inf.Name -ieq 'qcsp8250.inf')) {
          Write-Host "Skipping optional SPSS driver (pass -IncludeSpss to stage): $($inf.Name)" -ForegroundColor DarkGray
          continue
        }
        Invoke-DismAddDriver "${W}:\" $inf.FullName $inf.Name
      }
    }

    if ($needCdsp) {
      $cdspInf = Join-Path $stageRoot 'cdsp_ext\qcsubsys_ext_cdsp8250.inf'
      if (-not (Test-Path $cdspInf)) { Fail "Missing $cdspInf" }
      Invoke-DismAddDriver "${W}:\" $cdspInf 'cdsp_ext (Xiaomi Hexagon 698 CDSP)'

      if ($IncludeSlpi) {
        $slpiInf = Join-Path $stageRoot 'slpi_ext\qcsubsys_ext_scss8250.inf'
        if (Test-Path $slpiInf) {
          Invoke-DismAddDriver "${W}:\" $slpiInf 'slpi_ext (Xiaomi SLPI)'
        } else {
          Write-Host 'WARNING: -IncludeSlpi requested but slpi_ext\qcsubsys_ext_scss8250.inf not staged.' -ForegroundColor Yellow
        }
      }
    }

    if ($SyncVenusToGpu) {
      $qcdxDir = Find-StagedSubDir 'qcdx8250_pipa'
      $qcdxInf = if ($qcdxDir) { Join-Path $qcdxDir 'qcdx8250.inf' } else { '' }
      if ($qcdxInf -and (Test-Path $qcdxInf)) {
        Invoke-DismAddDriver "${W}:\" $qcdxInf 'qcdx8250_pipa (GPU + Xiaomi Venus qcvss8250.mbn)'
      } else {
        Write-Host 'WARNING: -SyncVenusToGpu requested but staged_drivers\qcdx8250_pipa\qcdx8250.inf not found.' -ForegroundColor Yellow
      }
    }

    $qcpepDir = Find-DriverArtifactDir 'qcpep8250'
    $qcpepInf = if ($qcpepDir) { Join-Path $qcpepDir 'qcpep8250.inf' } else { '' }
    if ($qcpepInf -and (Test-Path $qcpepInf)) {
      Invoke-DismAddDriver "${W}:\" $qcpepInf 'qcpep8250 (EPSS 3-cluster + QMP + VIDEOCC)'
    } else {
      Write-Host 'INFO: qcpep8250 CI artifact not found locally; keeping existing qcpep on tablet.' -ForegroundColor DarkYellow
    }

    Install-VerifyScripts $W

    Mount-OfflineHive 'PIPA_SYS' "$cfg\SYSTEM"
    Set-SocRegistryOffline $EnableCpuDvfs $EnableQmpLoadState
    Set-AcpiDevicesReinstall @('QCOM2523', 'QCOM2560', 'QCOM258A', 'QCOM251B', 'QCOM2519', 'QCOM2532', 'QCOM250C', 'QCOM2557')
    Dismount-OfflineHive 'PIPA_SYS'
  }

  & dism.exe /English /Image:"${W}:\" /Get-Drivers /Format:Table |
    Out-File (Join-Path $logsDir "drivers_after_phase16_${Mode}_$stamp.txt")

  Write-Host "`nPHASE 16 SOC / AI / VIDEO ($Mode) DONE." -ForegroundColor Green
  if ($bk) { Write-Host "Hive backup: $bk" -ForegroundColor Cyan }
  Write-Host 'Next: Boot Windows via fastboot boot (never flash), then inspect C:\woa_pipa_check\soc_ai_video_report.txt or run RUN_PHASE16_SOC_AI_VIDEO.bat -Mode VerifyOnline.' -ForegroundColor Cyan
}
catch {
  Write-Host "`nERROR: $_" -ForegroundColor Red
  throw
}
finally {
  Dismount-AllHives
  if ($script:WinDiskNumber -ge 0 -and $script:WinPartNumber -ge 0) {
    Dismount-PipaPartitionAccessPath -DiskNumber $script:WinDiskNumber -PartitionNumber $script:WinPartNumber -DriveLetter $script:WinDrive -AddedByScript $script:AddedAccessPath
  }
  if ($transcriptStarted) {
    try { Stop-Transcript | Out-Null } catch {}
  }
}

if (-not $NoPause) {
  Read-Host 'Press Enter to close'
}

# Phase 15: Offline deployment, registry configuration, and diagnostics for Touch IRQ (GPIO 39),
# Magnetic Hall Cover Lid Sensor (GPIO 110 / pipahall), and Qualcomm SLPI/SSC Sensors
# (Auto-Rotation Accel/Gyro + ALS) on Xiaomi Pad 6 (pipa).
#
# Runs while the tablet is in UEFI Mass Storage mode (hold Vol Down at Silicium screen or AutoMassStorageDxe).
# Uses pipa_disk_lib.ps1 for dynamic 128 GB / 256 GB / 512 GB 4K-sector GPT discovery, full System32\config
# hive snapshot, offline ROOT/AuthRoot/TrustedPublisher cert import, DISM offline driver staging,
# SLPI PIL memory-map override (0x88C00000 / 0x02F00000), and dump_sensors.cmd live diagnostics.
param(
  [ValidateSet('StageAll', 'HallOnly', 'SensorsOnly', 'TouchIrqOnly', 'Dump')]
  [string]$Mode = 'StageAll',
  [ValidateSet(0, 1)]
  [int]$EnableLidEvent = 1,
  [ValidateSet(0, 1)]
  [int]$TouchPollFallbackOnly = 0,
  [uint32]$SlpiMemoryAddress = 0x88C00000,
  [uint32]$SlpiMemoryReservation = 0x02F00000,
  [switch]$IncludeSlpiExt,
  [string]$WorkspaceRoot = '',
  [string]$KonaBspDir = '',
  [string]$DriverDir = '',
  [string]$StagedDriversDir = '',
  [string]$CertCer = '',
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
  Start-Transcript -Path (Join-Path $logsDir "phase15_${Mode}_$stamp.log") -Force | Out-Null
  $transcriptStarted = $true
} catch {
  Write-Host "WARNING: Could not start transcript: $_" -ForegroundColor Yellow
}

$diskLib = Join-Path $root 'pipa_disk_lib.ps1'
if (-not (Test-Path $diskLib)) {
  throw "Missing shared disk library: $diskLib"
}
. $diskLib

$script:LoadedHives = @{}
$script:WinDrive = ''
$script:WinDiskNumber = -1
$script:WinPartNumber = -1
$script:AddedAccessPath = $false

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

function Invoke-RegAddDword([string]$KeyPath, [string]$ValueName, [uint32]$ValueData) {
  $hexVal = ('0x{0:X8}' -f $ValueData)
  & reg.exe add $KeyPath /v $ValueName /t REG_DWORD /d $hexVal /f | Out-Null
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

function Find-KonaBspRoot {
  $cands = @()
  if ($KonaBspDir) {
    $cands += $KonaBspDir
    $parent = Split-Path $KonaBspDir -Parent
    if ($parent) { $cands += $parent }
  }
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

function Find-DriverArtifactDir([string]$PkgName) {
  $cands = @()
  if ($DriverDir) {
    $cands += (Join-Path $DriverDir $PkgName)
    $cands += (Join-Path $DriverDir "pipa-drivers-arm64\$PkgName")
  }
  $cands += @(
    (Join-Path $woaRoot "artifacts\pipa-drivers-arm64\$PkgName"),
    (Join-Path $repoRoot "artifacts\pipa-drivers-arm64\$PkgName"),
    (Join-Path $woaRoot "drivers_ci\$PkgName")
  )
  return Find-FirstExistingDir $cands
}

function Find-StagedSubDir([string]$SubName) {
  $cands = @()
  if ($StagedDriversDir) {
    $cands += (Join-Path $StagedDriversDir $SubName)
    $cands += $StagedDriversDir
  }
  $cands += @(
    (Join-Path $woaRoot "staged_drivers\$SubName"),
    (Join-Path $repoRoot "staged_drivers\$SubName")
  )
  return Find-FirstExistingDir $cands
}

function Find-CertCer([string]$ExplicitPath) {
  $cands = @()
  if ($ExplicitPath) { $cands += $ExplicitPath }
  if ($DriverDir) {
    $cands += (Join-Path $DriverDir 'pipa_test_cert.cer')
    $cands += (Join-Path $DriverDir 'pipa-drivers-arm64\pipa_test_cert.cer')
  }
  $cands += @(
    (Join-Path $woaRoot 'artifacts\pipa-drivers-arm64\pipa_test_cert.cer'),
    (Join-Path $repoRoot 'artifacts\pipa-drivers-arm64\pipa_test_cert.cer'),
    (Join-Path $woaRoot 'pipa_test_cert.cer')
  )
  return Find-FirstExistingFile $cands
}

function Import-OfflineCert([string]$CerPath) {
  $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CerPath)
  $thumb = $cert.Thumbprint.ToUpperInvariant()
  $raw = $cert.RawData
  $header = [byte[]](
    0x20,0x00,0x00,0x00, 0x01,0x00,0x00,0x00,
    ($raw.Length -band 0xFF), (($raw.Length -shr 8) -band 0xFF), (($raw.Length -shr 16) -band 0xFF), (($raw.Length -shr 24) -band 0xFF)
  )
  $blob = New-Object byte[] ($header.Length + $raw.Length)
  [Array]::Copy($header, 0, $blob, 0, $header.Length)
  [Array]::Copy($raw, 0, $blob, $header.Length, $raw.Length)

  foreach ($store in @('Root', 'AuthRoot', 'TrustedPublisher')) {
    $keyPath = "Registry::HKEY_LOCAL_MACHINE\PIPA_SW\Microsoft\SystemCertificates\$store\Certificates\$thumb"
    New-Item -Path $keyPath -Force | Out-Null
    Set-ItemProperty -Path $keyPath -Name 'Blob' -Value $blob -Type Binary
  }
  Write-Host "Imported test cert $thumb into offline Root/AuthRoot/TrustedPublisher" -ForegroundColor Green
}

function Invoke-DismAddDriver([string]$ImageRoot, [string]$InfPath, [string]$Label) {
  Write-Host "DISM /Add-Driver: $Label ($InfPath)" -ForegroundColor Cyan
  & dism.exe /English /Image:$ImageRoot /Add-Driver /Driver:$InfPath /ForceUnsigned
  if ($LASTEXITCODE -ne 0) {
    Fail "DISM /Add-Driver failed for $Label (exit $LASTEXITCODE)"
  }
}

function Set-AcpiDevicesReinstall([string[]]$HardwareIds) {
  $acpiRoot = 'Registry::HKEY_LOCAL_MACHINE\PIPA_SYS\ControlSet001\Enum\ACPI'
  if (-not (Test-Path $acpiRoot)) { return }
  foreach ($hid in $HardwareIds) {
    $hidKey = Join-Path $acpiRoot $hid
    if (-not (Test-Path $hidKey)) { continue }
    Get-ChildItem $hidKey -ErrorAction SilentlyContinue | ForEach-Object {
      $cur = 0
      try {
        $p = Get-ItemProperty $_.PSPath -Name 'ConfigFlags' -ErrorAction SilentlyContinue
        if ($null -ne $p.ConfigFlags) { $cur = [int]$p.ConfigFlags }
      } catch {}
      $newVal = $cur -bor 0x20  # CONFIGFLAG_REINSTALL
      Set-ItemProperty -Path $_.PSPath -Name 'ConfigFlags' -Value $newVal -Type DWord
      Write-Host ("Marked ACPI\{0}\{1} for reinstall (ConfigFlags=0x{2:X})" -f $hid, $_.PSChildName, $newVal) -ForegroundColor DarkCyan
    }
  }
}

function Set-SensorsRegistryOffline(
  [int]$LidEnable,
  [int]$TouchPollOnly,
  [uint32]$SlpiAddr,
  [uint32]$SlpiSize,
  [bool]$ConfigureHall,
  [bool]$ConfigureTouch,
  [bool]$ConfigureSensors
) {
  if ($ConfigureHall) {
    $hallParams = 'HKLM\PIPA_SYS\ControlSet001\Services\pipahall\Parameters'
    Invoke-RegAddDword $hallParams 'EnableLidEvent' ([uint32]$LidEnable)
    Invoke-RegAddDword $hallParams 'ActiveLow' 1
    Invoke-RegAddDword $hallParams 'DebounceMs' 15
    Write-Host "Configured pipahall: EnableLidEvent=$LidEnable ActiveLow=1 DebounceMs=15" -ForegroundColor Green
  }

  if ($ConfigureTouch) {
    $touchParams = 'HKLM\PIPA_SYS\ControlSet001\Services\nt36532spi\Parameters'
    Invoke-RegAddDword $touchParams 'PollFallbackOnly' ([uint32]$TouchPollOnly)
    Write-Host "Configured nt36532spi: PollFallbackOnly=$TouchPollOnly" -ForegroundColor Green
  }

  if ($ConfigureSensors) {
    # Override Kona MTP SLPI PIL memory reservation (0x97300000 / 0x1400000) with pipa DTS slpi_mem
    # (0x88C00000 / 0x02F00000, inside UEFI PIL Reserved 0x86200000..0x92700000).
    $pilRoot = 'Registry::HKEY_LOCAL_MACHINE\PIPA_SYS\ControlSet001\Enum\ACPI\QCOM251B'
    if (Test-Path $pilRoot) {
      Get-ChildItem $pilRoot -ErrorAction SilentlyContinue | ForEach-Object {
        $slpiKey = "HKLM\PIPA_SYS\ControlSet001\Enum\ACPI\QCOM251B\$($_.PSChildName)\Device Parameters\SubsystemLoad\SLPI"
        Invoke-RegAddDword $slpiKey 'MemoryAddress' $SlpiAddr
        Invoke-RegAddDword $slpiKey 'MemoryReservation' $SlpiSize
        Invoke-RegAddDword $slpiKey 'MemoryAlignment' 0x00100000
        Write-Host ("Configured PIL SLPI ({0}): MemoryAddress=0x{1:X8} MemoryReservation=0x{2:X8}" -f $_.PSChildName, $SlpiAddr, $SlpiSize) -ForegroundColor Green
      }
    } else {
      Write-Host 'NOTE: ACPI\QCOM251B Enum key not yet populated; PIL SLPI override will apply after first boot with qcpil8250.' -ForegroundColor Yellow
    }

    # Ensure Windows Auto-Rotation service (SensorService) is enabled and rotation is unlocked.
    $autoRot = 'HKLM\PIPA_SYS\ControlSet001\Control\AutoRotation'
    Invoke-RegAddDword $autoRot 'Enable' 1
    Invoke-RegAddDword $autoRot 'SlateEnable' 1
    Write-Host 'Configured Windows AutoRotation Enable=1 SlateEnable=1' -ForegroundColor Green
  }
}

function Install-DumpSensorsCmd([string]$DriveLetter) {
  $checkDir = "${DriveLetter}:\woa_pipa_check"
  New-Item -ItemType Directory -Force $checkDir | Out-Null
  $cmdPath = Join-Path $checkDir 'dump_sensors.cmd'
  $cmdBody = @'
@echo off
setlocal
set OUT=C:\woa_pipa_check\sensors_diag.txt
echo === woa-pipa Phase 15 Touch-IRQ / Hall / Sensors Diagnostics === > "%OUT%"
date /t >> "%OUT%"
time /t >> "%OUT%"

echo. >> "%OUT%"
echo --- PnP Devices (Touch / Hall / SLPI / Sensors) --- >> "%OUT%"
pnputil /enum-devices /instanceid "ACPI\QCOM250F*" >> "%OUT%" 2>&1
pnputil /enum-devices /instanceid "ACPI\PIPA0C0D*" >> "%OUT%" 2>&1
pnputil /enum-devices /instanceid "ACPI\QCOM251B*" >> "%OUT%" 2>&1
pnputil /enum-devices /instanceid "ACPI\QCOM2521*" >> "%OUT%" 2>&1
pnputil /enum-devices /instanceid "ACPI\QCOM256C*" >> "%OUT%" 2>&1
pnputil /enum-devices /class Sensor >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo --- pipahall Parameters and Live Status --- >> "%OUT%"
reg query "HKLM\SYSTEM\CurrentControlSet\Services\pipahall\Parameters" /s >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo --- nt36532spi Parameters --- >> "%OUT%"
reg query "HKLM\SYSTEM\CurrentControlSet\Services\nt36532spi\Parameters" /s >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo --- PIL SLPI Memory Map --- >> "%OUT%"
for /f "delims=" %%k in ('reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\QCOM251B" 2^>nul') do (
  reg query "%%k\Device Parameters\SubsystemLoad\SLPI" >> "%OUT%" 2>&1
)

echo. >> "%OUT%"
echo --- AutoRotation and SensorService --- >> "%OUT%"
reg query "HKLM\SYSTEM\CurrentControlSet\Control\AutoRotation" >> "%OUT%" 2>&1
sc query SensorService >> "%OUT%" 2>&1
sc query SensrSvc >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo --- Wake-Armed Devices --- >> "%OUT%"
powercfg /devicequery wake_armed >> "%OUT%" 2>&1
'@
  Set-Content -Path $cmdPath -Value $cmdBody -Encoding ASCII
  Write-Host "Installed live diagnostics script: $cmdPath" -ForegroundColor Green
}

function Dump-OfflineSensorsTelemetry([string]$DriveLetter) {
  Write-Host '=== Offline Touch-IRQ / Hall / Sensors Telemetry ===' -ForegroundColor Cyan
  foreach ($k in @(
    'HKLM\PIPA_SYS\ControlSet001\Services\pipahall\Parameters',
    'HKLM\PIPA_SYS\ControlSet001\Services\pipahall\Parameters\Status',
    'HKLM\PIPA_SYS\ControlSet001\Services\nt36532spi\Parameters',
    'HKLM\PIPA_SYS\ControlSet001\Control\AutoRotation'
  )) {
    Write-Host "`n[$k]" -ForegroundColor Yellow
    & reg.exe query $k 2>&1 | ForEach-Object { Write-Host "  $_" }
  }

  $checkDir = "${DriveLetter}:\woa_pipa_check"
  if (Test-Path $checkDir) {
    $outCopy = Join-Path $logsDir "tablet_sensors_$stamp"
    $hits = @(Get-ChildItem $checkDir -File -ErrorAction SilentlyContinue | Where-Object {
      $_.Name -like '*sensor*' -or $_.Name -like '*hall*'
    })
    if ($hits.Count -gt 0) {
      New-Item -ItemType Directory -Force $outCopy | Out-Null
      foreach ($h in $hits) { Copy-Item -Path $h.FullName -Destination $outCopy -Force }
      Write-Host "Copied $($hits.Count) sensor/hall log(s) from C:\woa_pipa_check\ -> $outCopy" -ForegroundColor Green
    } else {
      Write-Host 'No *sensor*/*hall* logs in C:\woa_pipa_check\ yet (boot Windows and run C:\woa_pipa_check\dump_sensors.cmd).' -ForegroundColor Yellow
    }
  }
}

try {
  $pipaDisk = Find-PipaDisk
  if (-not $pipaDisk) {
    Fail 'Tablet disk not found as 4K-sector pipa GPT (is Mass Storage active?). Never initialize.'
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
    $bk = Join-Path $root "config_snapshot_$stamp"
    New-Item -ItemType Directory -Force $bk | Out-Null
    & robocopy.exe $cfg $bk /MIR /B /R:1 /W:1 /NFL /NDL /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { Fail "robocopy registry snapshot failed (exit $LASTEXITCODE)" }
    Write-Host "Snapshot: $bk ($((Get-ChildItem $bk -Recurse -Force | Measure-Object Length -Sum).Sum) bytes)"
    Set-Content (Join-Path $root 'LAST_CONFIG_SNAPSHOT.txt') $bk
  }

  $doTouch = ($Mode -in @('StageAll', 'TouchIrqOnly'))
  $doHall = ($Mode -in @('StageAll', 'HallOnly'))
  $doSensors = ($Mode -in @('StageAll', 'SensorsOnly'))

  if ($Mode -ne 'Dump') {
    $cerPath = Find-CertCer $CertCer
    if (-not $cerPath -and ($doTouch -or $doHall -or $IncludeSlpiExt)) {
      Fail 'pipa_test_cert.cer not found. Download CI artifact pipa-drivers-arm64 or pass -CertCer / -DriverDir.'
    }

    $touchInf = ''
    if ($doTouch) {
      $touchDir = Find-DriverArtifactDir 'nt36532spi'
      $touchInf = if ($touchDir) { Join-Path $touchDir 'nt36532spi.inf' } else { '' }
      if (-not $touchInf -or -not (Test-Path $touchInf -PathType Leaf)) {
        Fail 'Signed CI package nt36532spi\nt36532spi.inf not found. Download pipa-drivers-arm64 or pass -DriverDir.'
      }
    }

    $hallInf = ''
    if ($doHall) {
      $hallDir = Find-DriverArtifactDir 'pipahall'
      $hallInf = if ($hallDir) { Join-Path $hallDir 'pipahall.inf' } else { '' }
      if (-not $hallInf -or -not (Test-Path $hallInf -PathType Leaf)) {
        Fail 'Signed CI package pipahall\pipahall.inf not found. Download pipa-drivers-arm64 or pass -DriverDir.'
      }
    }

    $sensorKonaInfs = @()
    $slpiExtInf = ''
    if ($doSensors) {
      $konaRoot = Find-KonaBspRoot
      if (-not $konaRoot) {
        Fail 'kona_bsp directory not found (must contain Drivers\ and Extensions\). Pass -KonaBspDir <path>.'
      }
      $relList = @(
        'Drivers\SOC\HexagonLoader\qcpil8250.inf',
        'Drivers\Subsystems\CombinedSubsystem\qcsubsys8250.inf',
        'Drivers\Subsystems\ProtectionDomainServiceRegistry\qcpdsr.inf',
        'Drivers\SOC\Transports\QcTftpKmdf.inf',
        'Drivers\Audio\RPC\ADSPRPC\qcadsprpc8250.inf',
        'Drivers\Sensors\SSC\qcSensors8250.inf',
        'Extensions\Sensors\MTP\qcSensorsConfig8250.inf'
      )
      foreach ($rel in $relList) {
        $p = Join-Path $konaRoot $rel
        if (-not (Test-Path $p -PathType Leaf)) {
          Fail "Missing Kona BSP Sensors/SLPI INF: $p"
        }
        $sensorKonaInfs += [pscustomobject]@{ Rel = $rel; FullPath = $p }
      }

      if ($IncludeSlpiExt) {
        $sensorsPipaDir = Find-StagedSubDir 'sensors_pipa'
        if (-not $sensorsPipaDir) {
          Fail 'staged_drivers\sensors_pipa not found. Squash Xiaomi slpi.mdt -> qcslpi8250.mbn and re-sign qcsubsys_ext_scss8250.cat first (see docs/SENSORS_HALL_GUIDE.md).'
        }
        $slpiExtInf = Join-Path $sensorsPipaDir 'qcsubsys_ext_scss8250.inf'
        $slpiMbn = Join-Path $sensorsPipaDir 'qcslpi8250.mbn'
        if (-not (Test-Path $slpiExtInf -PathType Leaf) -or -not (Test-Path $slpiMbn -PathType Leaf)) {
          Fail "Incomplete staged_drivers\sensors_pipa (need qcsubsys_ext_scss8250.inf and Xiaomi-signed qcslpi8250.mbn)."
        }
        # Refuse accidentally staging unmodified Kona MTP qcslpi8250.mbn (fails Xiaomi TZ PIL auth).
        $konaSlpiMbn = Join-Path $konaRoot 'Extensions\Subsystems\Sensors\qcslpi8250.mbn'
        if (Test-Path $konaSlpiMbn -PathType Leaf) {
          $hStaged = (Get-FileHash -Path $slpiMbn -Algorithm SHA256).Hash
          $hKona = (Get-FileHash -Path $konaSlpiMbn -Algorithm SHA256).Hash
          if ($hStaged -eq $hKona) {
            Fail 'Refusing to stage raw Kona qcslpi8250.mbn (identical SHA-256 to Kona BSP; will fail Xiaomi TZ PIL auth). Squash Xiaomi slpi.mdt first.'
          }
        }
      }
    }

    Mount-OfflineHive 'PIPA_SW' "$cfg\SOFTWARE"
    if ($cerPath) { Import-OfflineCert $cerPath }
    Invoke-RegAddSz 'HKLM\PIPA_SW\Microsoft\Windows\CurrentVersion\Run' 'PipaSensorsLogs' 'cmd /c C:\woa_pipa_check\dump_sensors.cmd'
    Dismount-OfflineHive 'PIPA_SW'

    if ($touchInf) {
      Invoke-DismAddDriver "${W}:\" $touchInf 'nt36532spi (GPIO39 IRQ)'
    }
    if ($hallInf) {
      Invoke-DismAddDriver "${W}:\" $hallInf 'pipahall (GPIO110 Lid)'
    }
    if ($doSensors) {
      foreach ($item in $sensorKonaInfs) {
        Invoke-DismAddDriver "${W}:\" $item.FullPath $item.Rel
      }
      if ($slpiExtInf) {
        Invoke-DismAddDriver "${W}:\" $slpiExtInf 'sensors_pipa (Xiaomi SLPI)'
      } else {
        Write-Host 'NOTE: Skipping qcsubsys_ext_scss8250.inf (pass -IncludeSlpiExt once Xiaomi-signed staged_drivers\sensors_pipa is prepared).' -ForegroundColor Yellow
      }
    }

    Install-DumpSensorsCmd $W

    $reinstallIds = @()
    if ($doTouch) { $reinstallIds += 'QCOM250F' }
    if ($doHall) { $reinstallIds += 'PIPA0C0D' }
    if ($doSensors) { $reinstallIds += @('QCOM251B', 'QCOM2521', 'QCOM256C', 'QCOM259F', 'QCOM25A0') }

    Mount-OfflineHive 'PIPA_SYS' "$cfg\SYSTEM"
    Set-SensorsRegistryOffline $EnableLidEvent $TouchPollFallbackOnly $SlpiMemoryAddress $SlpiMemoryReservation $doHall $doTouch $doSensors
    Set-AcpiDevicesReinstall $reinstallIds
    Dismount-OfflineHive 'PIPA_SYS'
  } else {
    Install-DumpSensorsCmd $W
    Mount-OfflineHive 'PIPA_SYS' "$cfg\SYSTEM"
    Dump-OfflineSensorsTelemetry $W
    Dismount-OfflineHive 'PIPA_SYS'
  }

  & dism.exe /English /Image:"${W}:\" /Get-Drivers /Format:Table |
    Out-File (Join-Path $logsDir "drivers_after_phase15_${Mode}_$stamp.txt")

  Write-Host "`nPHASE 15 TOUCH-IRQ / HALL / SENSORS ($Mode) DONE." -ForegroundColor Green
  if ($bk) { Write-Host "Hive backup: $bk" -ForegroundColor Cyan }
  Write-Host 'Remember: Test UEFI built with --pipa-touch-irq --pipa-hall via fastboot boot before flashing.' -ForegroundColor Cyan
}
catch {
  Write-Host "`nERROR: $_" -ForegroundColor Red
  throw
}
finally {
  Dismount-AllHives
  Dismount-PipaPartitionAccessPath -DiskNumber $script:WinDiskNumber -PartitionNumber $script:WinPartNumber -DriveLetter $script:WinDrive -AddedByScript $script:AddedAccessPath
  if ($transcriptStarted) {
    try { Stop-Transcript | Out-Null } catch {}
  }
}

if (-not $NoPause) {
  Read-Host 'Press Enter to close'
}

<#
.SYNOPSIS
  One-click on-device diagnostic collector for Windows 11 ARM64 on Xiaomi Pad 6 (pipa).
.DESCRIPTION
  Collects PnP devices (all + problem devices with DEVPKEY_Device_ProblemStatus),
  registry Parameters/Status for all 11 custom woa-pipa drivers, System/Kernel-PnP/
  WHEA/BugCheck/Display event logs (last 200 entries), CPU/GPU/Audio/Wi-Fi/BT/Battery/
  Sensors snapshots, and up to 5 newest C:\Windows\Minidump\*.dmp files, then compresses
  everything into C:\pipa-logs\pipa-diag-YYYYMMDD-HHMMSS.zip and prints a health summary.
  Compatible with Windows PowerShell 5.1+.
#>
param(
  [string]$OutDir = 'C:\pipa-logs',
  [int]$MaxEventEntries = 200,
  [int]$MaxDumps = 5,
  [switch]$SkipDumps,
  [switch]$NoPause
)

$ErrorActionPreference = 'Continue'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
if (-not (Test-Path $OutDir)) {
  New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
}

$workDir = Join-Path $OutDir "pipa-diag-$stamp"
$zipPath = Join-Path $OutDir "pipa-diag-$stamp.zip"
New-Item -ItemType Directory -Force -Path $workDir | Out-Null

Write-Host "======================================================================" -ForegroundColor Cyan
Write-Host "Xiaomi Pad 6 (pipa / SM8250-AC) One-Click Diagnostic Collector" -ForegroundColor Cyan
Write-Host "Output archive: $zipPath" -ForegroundColor Cyan
Write-Host "======================================================================" -ForegroundColor Cyan

function Save-Text([string]$RelPath, [string]$Content) {
  $full = Join-Path $workDir $RelPath
  $parent = Split-Path $full -Parent
  if ($parent -and -not (Test-Path $parent)) {
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
  }
  Set-Content -Path $full -Value $Content -Encoding UTF8
}

# 1. PnP Devices (All + Problem Devices with DEVPKEY_Device_ProblemStatus)
Write-Host "[1/6] Collecting PnP devices and problem status..." -ForegroundColor Yellow
$allPnp = @(Get-PnpDevice -ErrorAction SilentlyContinue)
$allPnp | Sort-Object Class, Status, FriendlyName |
  Select-Object Status, Class, FriendlyName, InstanceId, Problem |
  Format-Table -AutoSize | Out-String -Width 300 |
  Set-Content -Path (Join-Path $workDir 'pnp_all_devices.txt') -Encoding UTF8

$problemPnp = @($allPnp | Where-Object { $_.Status -ne 'OK' -or ($_.Problem -and $_.Problem -ne 'CM_PROB_NONE') })
$problemReport = New-Object System.Collections.Generic.List[string]
foreach ($dev in $problemPnp) {
  $probStatus = ''
  $drvVer = ''
  try {
    $psProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName 'DEVPKEY_Device_ProblemStatus' -ErrorAction SilentlyContinue
    if ($psProp -and $null -ne $psProp.Data) {
      if ($psProp.Data -is [int] -or $psProp.Data -is [uint32]) {
        $probStatus = ('0x{0:X8}' -f [uint32]$psProp.Data)
      } else {
        $probStatus = "$($psProp.Data)"
      }
    }
    $dvProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue
    if ($dvProp -and $dvProp.Data) { $drvVer = "$($dvProp.Data)" }
  } catch {}
  $problemReport.Add(
    ("Status={0} | Class={1} | Problem={2} | ProblemStatus={3} | DriverVer={4} | Name={5} | Id={6}" -f `
      $dev.Status, $dev.Class, $dev.Problem, $probStatus, $drvVer, $dev.FriendlyName, $dev.InstanceId)
  )
}
if ($problemReport.Count -eq 0) {
  Save-Text 'pnp_problem_devices.txt' 'No problem PnP devices detected.'
} else {
  Save-Text 'pnp_problem_devices.txt' ($problemReport -join "`r`n")
}

# 2. Custom Driver Registry Exports (Services\<name>\{Parameters,Status} for all 11 drivers)
Write-Host "[2/6] Exporting registry Parameters/Status for 11 custom drivers..." -ForegroundColor Yellow
$regDir = Join-Path $workDir 'registry'
New-Item -ItemType Directory -Force -Path $regDir | Out-Null

$customDrivers = @(
  'qcpep8250', 'qcpep', 'qcpep_8480',
  'pipagpu', 'ktz8866', 'nt36532spi', 'pipahall',
  'pipapwr', 'pipabt', 'pipaamp', 'pipabatt', 'pipausbc', 'pipafg'
)
$svcSummary = New-Object System.Collections.Generic.List[string]
foreach ($drv in $customDrivers) {
  $svc = Get-Service -Name $drv -ErrorAction SilentlyContinue
  $svcState = if ($svc) { "$($svc.Status) ($($svc.StartType))" } else { 'NotInstalled' }
  $svcSummary.Add(("{0,-14} : {1}" -f $drv, $svcState))

  foreach ($sub in @('Parameters', 'Status')) {
    $regPath = "HKLM\SYSTEM\CurrentControlSet\Services\$drv\$sub"
    $outReg = Join-Path $regDir "${drv}_${sub}.txt"
    $qOut = & reg.exe query $regPath /s 2>&1
    if ($LASTEXITCODE -eq 0) {
      $qOut | Out-File -FilePath $outReg -Encoding UTF8
    }
  }
}
Save-Text 'services_status.txt' ($svcSummary -join "`r`n")

# 3. Event Logs (System / Kernel-PnP / WHEA / BugCheck / Display — last N entries)
Write-Host "[3/6] Exporting System / Kernel-PnP / WHEA / BugCheck / Display event logs..." -ForegroundColor Yellow
$evtDir = Join-Path $workDir 'event_logs'
New-Item -ItemType Directory -Force -Path $evtDir | Out-Null

function Export-EventQuery([string]$FileName, [hashtable]$Filter) {
  $dst = Join-Path $evtDir $FileName
  try {
    $events = @(Get-WinEvent -FilterHashtable $Filter -MaxEvents $MaxEventEntries -ErrorAction Stop)
    if ($events.Count -eq 0) {
      Set-Content -Path $dst -Value 'No matching events.' -Encoding UTF8
      return
    }
    $lines = foreach ($e in $events) {
      $msg = if ($e.Message) { ($e.Message -replace "[\r\n]+", ' ') } else { '' }
      if ($msg.Length -gt 400) { $msg = $msg.Substring(0, 400) + '...' }
      "[{0}] Level={1} Id={2} Provider={3} | {4}" -f $e.TimeCreated.ToString('yyyy-MM-dd HH:mm:ss'), $e.LevelDisplayName, $e.Id, $e.ProviderName, $msg
    }
    Set-Content -Path $dst -Value ($lines -join "`r`n") -Encoding UTF8
  } catch {
    Set-Content -Path $dst -Value ("No events or query unavailable: {0}" -f $_.Exception.Message) -Encoding UTF8
  }
}

Export-EventQuery 'system_last200.txt' @{ LogName = 'System' }
Export-EventQuery 'kernel_pnp_last200.txt' @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-Kernel-PnP' }
Export-EventQuery 'whea_last200.txt' @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-WHEA-Logger' }
Export-EventQuery 'bugcheck_last200.txt' @{ LogName = 'System'; ProviderName = @('Microsoft-Windows-WER-SystemErrorReporting', 'BugCheck', 'Microsoft-Windows-Kernel-Power') }
Export-EventQuery 'display_last200.txt' @{ LogName = 'System'; ProviderName = @('Display', 'DXGKrnl') }

# 4. Hardware Subsystems Snapshot (CPU, GPU, Audio, Wi-Fi/BT, Battery, Sensors, TPM)
Write-Host "[4/6] Capturing CPU, GPU, Audio, Wi-Fi/BT, Battery, and Sensors snapshots..." -ForegroundColor Yellow

# CPU
$procs = @(Get-CimInstance Win32_Processor -ErrorAction SilentlyContinue)
$cpuLines = New-Object System.Collections.Generic.List[string]
foreach ($p in $procs) {
  $cpuLines.Add(("Name={0} | Cores={1} | Logical={2} | MaxClock={3} MHz | CurrentClock={4} MHz" -f `
    $p.Name, $p.NumberOfCores, $p.NumberOfLogicalProcessors, $p.MaxClockSpeed, $p.CurrentClockSpeed))
}
try {
  $freqSamples = Get-Counter '\Processor Information(0,*)\Processor Frequency' -ErrorAction Stop
  foreach ($s in $freqSamples.CounterSamples) {
    $cpuLines.Add(("Counter {0}: {1} MHz" -f $s.InstanceName, [int]$s.CookedValue))
  }
} catch {
  $cpuLines.Add("Processor Frequency counter unavailable: $($_.Exception.Message)")
}
Save-Text 'hw_cpu.txt' ($cpuLines -join "`r`n")

# GPU / Display
$gpuOut = New-Object System.Collections.Generic.List[string]
$vcs = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue)
foreach ($vc in $vcs) {
  $gpuOut.Add(("Adapter={0} | Status={1} | DriverVer={2} | Mode={3}x{4}@{5}Hz | BPP={6}" -f `
    $vc.Name, $vc.Status, $vc.DriverVersion, $vc.CurrentHorizontalResolution, $vc.CurrentVerticalResolution, $vc.CurrentRefreshRate, $vc.CurrentBitsPerPixel))
}
Save-Text 'hw_gpu_display.txt' ($gpuOut -join "`r`n")

# Audio
$audOut = New-Object System.Collections.Generic.List[string]
$soundDevs = @(Get-CimInstance Win32_SoundDevice -ErrorAction SilentlyContinue)
foreach ($sd in $soundDevs) {
  $audOut.Add(("SoundDevice={0} | Status={1} | Mfg={2}" -f $sd.Name, $sd.Status, $sd.Manufacturer))
}
$audEndpoints = @($allPnp | Where-Object { $_.Class -eq 'AudioEndpoint' })
foreach ($ep in $audEndpoints) {
  $audOut.Add(("AudioEndpoint=[{0}] {1} ({2})" -f $ep.Status, $ep.FriendlyName, $ep.InstanceId))
}
Save-Text 'hw_audio.txt' ($audOut -join "`r`n")

# Wi-Fi & Bluetooth
$netOut = New-Object System.Collections.Generic.List[string]
$adapters = @(Get-NetAdapter -ErrorAction SilentlyContinue)
foreach ($a in $adapters) {
  $netOut.Add(("NetAdapter={0} | Status={1} | LinkSpeed={2} | Desc={3}" -f $a.Name, $a.Status, $a.LinkSpeed, $a.InterfaceDescription))
}
$btDevs = @($allPnp | Where-Object { $_.Class -eq 'Bluetooth' })
foreach ($b in $btDevs) {
  $netOut.Add(("Bluetooth=[{0}] {1} ({2})" -f $b.Status, $b.FriendlyName, $b.InstanceId))
}
Save-Text 'hw_wifi_bt.txt' ($netOut -join "`r`n")
(& netsh.exe wlan show drivers 2>&1) | Out-File -FilePath (Join-Path $workDir 'hw_wlan_drivers.txt') -Encoding UTF8
(& netsh.exe wlan show interfaces 2>&1) | Out-File -FilePath (Join-Path $workDir 'hw_wlan_interfaces.txt') -Encoding UTF8

# Battery, Sensors & TPM
$battOut = New-Object System.Collections.Generic.List[string]
$batts = @(Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue)
foreach ($b in $batts) {
  $battOut.Add(("Battery={0} | Status={1} | Charge={2}% | BatteryStatus={3} | DesignVoltage={4} mV" -f `
    $b.Name, $b.Status, $b.EstimatedChargeRemaining, $b.BatteryStatus, $b.DesignVoltage))
}
$sensDevs = @($allPnp | Where-Object { $_.Class -in @('Sensor', 'Proximity', 'HIDClass') -and ($_.FriendlyName -match 'Sensor|Lid|Hall|Touch|Accelerometer|Gyro|Light|NFC') })
foreach ($s in $sensDevs) {
  $battOut.Add(("Sensor/Input=[{0}] {1} ({2})" -f $s.Status, $s.FriendlyName, $s.InstanceId))
}
try {
  $tpm = Get-Tpm -ErrorAction Stop
  $battOut.Add(("TPM: Present={0} Ready={1} Enabled={2} Activated={3}" -f $tpm.TpmPresent, $tpm.TpmReady, $tpm.TpmEnabled, $tpm.TpmActivated))
} catch {
  $battOut.Add("TPM: unavailable ($($_.Exception.Message))")
}
Save-Text 'hw_battery_sensors_tpm.txt' ($battOut -join "`r`n")

# 5. Minidumps (up to MaxDumps newest)
$dumpCount = 0
if (-not $SkipDumps) {
  Write-Host "[5/6] Checking C:\Windows\Minidump for recent crash dumps..." -ForegroundColor Yellow
  $minidumpDir = Join-Path $env:SystemRoot 'Minidump'
  if (Test-Path $minidumpDir) {
    $dumps = @(Get-ChildItem -Path $minidumpDir -Filter '*.dmp' -File -ErrorAction SilentlyContinue |
      Sort-Object LastWriteTime -Descending | Select-Object -First $MaxDumps)
    if ($dumps.Count -gt 0) {
      $dstDumpDir = Join-Path $workDir 'minidumps'
      New-Item -ItemType Directory -Force -Path $dstDumpDir | Out-Null
      foreach ($d in $dumps) {
        Copy-Item -Path $d.FullName -Destination $dstDumpDir -Force -ErrorAction SilentlyContinue
        $dumpCount++
      }
    }
  }
} else {
  Write-Host "[5/6] Skipping minidumps (-SkipDumps specified)." -ForegroundColor DarkGray
}

# Build concise health summary table
$totalLogical = ($procs | Measure-Object -Property NumberOfLogicalProcessors -Sum).Sum
$gpuOk = @($vcs | Where-Object { $_.Status -eq 'OK' -and $_.Name -notmatch 'Microsoft Basic' }).Count
$audOk = @($audEndpoints | Where-Object { $_.Status -eq 'OK' }).Count
$wifiOk = @($adapters | Where-Object { $_.InterfaceDescription -match 'Wi-Fi|Wireless|Qualcomm|QCA|FastConnect' -and $_.Status -ne 'Not Present' }).Count
$btOk = @($btDevs | Where-Object { $_.Status -eq 'OK' }).Count
$battOk = $batts.Count
$cdspOk = @($allPnp | Where-Object { $_.InstanceId -like '*QCOM2523*' -and $_.Status -eq 'OK' }).Count
$hallOk = @($allPnp | Where-Object { $_.InstanceId -like '*PIPA0C0D*' -and $_.Status -eq 'OK' }).Count

$summaryRows = @(
  [pscustomobject]@{ Subsystem = 'CPU Cores';      State = $(if ($totalLogical -ge 8) { 'OK' } else { 'WARN' }); Details = "Logical=$totalLogical (expected 8)" },
  [pscustomobject]@{ Subsystem = 'GPU / Display';  State = $(if ($gpuOk -gt 0) { 'OK' } else { 'WARN' });        Details = "HardwareAdapters=$gpuOk" },
  [pscustomobject]@{ Subsystem = 'Audio';          State = $(if ($audOk -gt 0) { 'OK' } else { 'WARN' });        Details = "ActiveEndpoints=$audOk" },
  [pscustomobject]@{ Subsystem = 'Wi-Fi / BT';     State = $(if ($wifiOk -gt 0 -or $btOk -gt 0) { 'OK' } else { 'WARN' }); Details = "WiFi=$wifiOk BT_OK=$btOk" },
  [pscustomobject]@{ Subsystem = 'Battery';        State = $(if ($battOk -gt 0) { 'OK' } else { 'WARN' });       Details = "Win32_Battery=$battOk" },
  [pscustomobject]@{ Subsystem = 'CDSP (AI)';      State = $(if ($cdspOk -gt 0) { 'OK' } else { 'INFO' });       Details = "QCOM2523_OK=$cdspOk" },
  [pscustomobject]@{ Subsystem = 'Hall Lid';       State = $(if ($hallOk -gt 0) { 'OK' } else { 'INFO' });       Details = "PIPA0C0D_OK=$hallOk" },
  [pscustomobject]@{ Subsystem = 'PnP Problems';   State = $(if ($problemPnp.Count -eq 0) { 'OK' } else { 'WARN' }); Details = "ProblemDevices=$($problemPnp.Count)" },
  [pscustomobject]@{ Subsystem = 'Minidumps';      State = $(if ($dumpCount -eq 0) { 'OK' } else { 'WARN' });    Details = "Copied=$dumpCount (SkipDumps=$SkipDumps)" }
)
$summaryText = ($summaryRows | Format-Table -AutoSize | Out-String)
Save-Text 'summary.txt' $summaryText

# 6. Compress into ZIP archive
Write-Host "[6/6] Compressing diagnostics to $zipPath..." -ForegroundColor Yellow
if (Test-Path $zipPath) { Remove-Item -Path $zipPath -Force }
try {
  Compress-Archive -Path (Join-Path $workDir '*') -DestinationPath $zipPath -CompressionLevel Optimal -Force -ErrorAction Stop
} catch {
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  [System.IO.Compression.ZipFile]::CreateFromDirectory($workDir, $zipPath)
}

Write-Host "`n=== PIPA DIAGNOSTIC HEALTH SUMMARY ===" -ForegroundColor Cyan
foreach ($row in $summaryRows) {
  $col = switch ($row.State) {
    'OK'   { 'Green' }
    'WARN' { 'Yellow' }
    default { 'Gray' }
  }
  Write-Host ("  {0,-14} [{1,-4}] {2}" -f $row.Subsystem, $row.State, $row.Details) -ForegroundColor $col
}
Write-Host "`nArchive created: $zipPath" -ForegroundColor Green

if (-not $NoPause) {
  Read-Host 'Press Enter to close'
}

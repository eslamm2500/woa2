# Install, uninstall, or check status of pipa-audio-sync on Xiaomi Pad 6 (Windows 11 ARM64).
# Must be run in an Administrator PowerShell prompt.
param(
  [ValidateSet('Service', 'Task', 'Uninstall', 'Status')]
  [string]$Mode = 'Service',
  [string]$BinaryPath = '',
  [string]$InstallDir = 'C:\Program Files\PipaAudioSync',
  [double]$MinAttenDb = 0.0,
  [double]$RangeDb = 48.0,
  [string]$EndpointFilter = '',
  [switch]$MuteOnMismatch
)

$ErrorActionPreference = 'Stop'
$ServiceName = 'PipaAudioSync'
$TaskName = 'PipaAudioSync'

function Assert-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($id)
  if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'This script must be run as Administrator.'
  }
}

function Find-Binary {
  if ($BinaryPath) {
    if (-not (Test-Path $BinaryPath -PathType Leaf)) {
      throw "Binary not found: $BinaryPath"
    }
    return (Resolve-Path $BinaryPath).Path
  }
  $candidates = @(
    (Join-Path $PSScriptRoot 'ARM64\Release\pipa-audio-sync.exe'),
    (Join-Path $PSScriptRoot 'pipa-audio-sync.exe'),
    (Join-Path $PSScriptRoot 'x64\Release\pipa-audio-sync.exe'),
    (Join-Path $InstallDir 'pipa-audio-sync.exe')
  )
  foreach ($c in $candidates) {
    if (Test-Path $c -PathType Leaf) {
      return (Resolve-Path $c).Path
    }
  }
  throw 'pipa-audio-sync.exe not found. Build pipa_audio_sync.vcxproj (Release|ARM64) or pass -BinaryPath.'
}

function Build-ExtraArgs {
  $parts = @()
  if ($MinAttenDb -gt 0.0) { $parts += "--min-atten-db $MinAttenDb" }
  if ($RangeDb -ne 48.0) { $parts += "--range-db $RangeDb" }
  if ($EndpointFilter) { $parts += "--endpoint-filter `"$EndpointFilter`"" }
  if ($MuteOnMismatch) { $parts += '--mute-on-mismatch' }
  return ($parts -join ' ')
}

function Remove-Existing {
  $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
  if ($svc) {
    if ($svc.Status -ne 'Stopped') {
      Stop-Service -Name $ServiceName -Force -ErrorAction SilentlyContinue
      Start-Sleep -Milliseconds 500
    }
    & sc.exe delete $ServiceName | Out-Null
    Write-Host "Removed Windows Service '$ServiceName'." -ForegroundColor Yellow
  }

  $task = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
  if ($task) {
    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false
    Write-Host "Removed Scheduled Task '$TaskName'." -ForegroundColor Yellow
  }
}

if ($Mode -eq 'Status') {
  Write-Host '=== PipaAudioSync Service / Task Status ===' -ForegroundColor Cyan
  $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
  if ($svc) {
    Write-Host "  Service : $($svc.Name) ($($svc.Status), $($svc.StartType))" -ForegroundColor Green
  } else {
    Write-Host '  Service : not installed' -ForegroundColor DarkGray
  }
  $task = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
  if ($task) {
    Write-Host "  Task    : $($task.TaskName) ($($task.State))" -ForegroundColor Green
  } else {
    Write-Host '  Task    : not installed' -ForegroundColor DarkGray
  }

  $installedExe = Join-Path $InstallDir 'pipa-audio-sync.exe'
  if (Test-Path $installedExe) {
    Write-Host ''
    & $installedExe --status
  }
  exit 0
}

Assert-Admin

if ($Mode -eq 'Uninstall') {
  Remove-Existing
  if (Test-Path $InstallDir) {
    Remove-Item -Path $InstallDir -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host "Removed $InstallDir" -ForegroundColor Yellow
  }
  Write-Host 'Uninstall complete.' -ForegroundColor Green
  exit 0
}

$srcExe = Find-Binary
Remove-Existing

New-Item -ItemType Directory -Force $InstallDir | Out-Null
$dstExe = Join-Path $InstallDir 'pipa-audio-sync.exe'
if ($srcExe -ne $dstExe) {
  Copy-Item -Path $srcExe -Destination $dstExe -Force
}

$extraArgs = Build-ExtraArgs

if ($Mode -eq 'Service') {
  $binCmd = if ($extraArgs) { "`"$dstExe`" --service $extraArgs" } else { "`"$dstExe`" --service" }
  & sc.exe create $ServiceName binPath= $binCmd start= auto depend= Audiosrv DisplayName= "Xiaomi Pad 6 Speaker Volume Sync" | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "sc.exe create failed (exit $LASTEXITCODE)" }
  & sc.exe description $ServiceName "Synchronizes Windows master audio volume and mute state to quad AW88261 amplifiers via pipaamp.sys." | Out-Null
  & sc.exe failure $ServiceName reset= 86400 actions= restart/3000/restart/5000/restart/10000 | Out-Null
  Start-Service -Name $ServiceName
  Write-Host "Installed and started Windows Service '$ServiceName' ($dstExe)." -ForegroundColor Green
} elseif ($Mode -eq 'Task') {
  $argStr = if ($extraArgs) { "--watch $extraArgs" } else { '--watch' }
  $action = New-ScheduledTaskAction -Execute $dstExe -Argument $argStr
  $trigger = New-ScheduledTaskTrigger -AtLogOn
  $principal = New-ScheduledTaskPrincipal -GroupId 'BUILTIN\Users' -RunLevel Highest
  $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1) -ExecutionTimeLimit ([TimeSpan]::Zero)
  Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Description 'Sync Windows master volume/mute to pipaamp.sys' | Out-Null
  Start-ScheduledTask -TaskName $TaskName
  Write-Host "Installed and started Logon Scheduled Task '$TaskName' ($dstExe)." -ForegroundColor Green
}

Write-Host ''
& $dstExe --status

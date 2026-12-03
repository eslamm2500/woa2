<#
.SYNOPSIS
  Install, check, or uninstall pipa-control.exe as a Windows logon tray utility on Xiaomi Pad 6 (pipa).

.EXAMPLE
  .\install_pipa_control.ps1 -Action Install
  .\install_pipa_control.ps1 -Action Install -Mode Task
  .\install_pipa_control.ps1 -Action Status
  .\install_pipa_control.ps1 -Action Uninstall
#>
param(
  [ValidateSet('Install', 'Uninstall', 'Status')]
  [string]$Action = 'Install',
  [ValidateSet('RunKey', 'Task')]
  [string]$Mode = 'RunKey',
  [string]$ExePath = '',
  [string]$InstallDir = "$env:ProgramFiles\woa-pipa\pipa-control"
)

$ErrorActionPreference = 'Stop'
$taskName = 'PipaControlTray'
$runRegPath = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$runValueName = 'PipaControl'

function Find-ControlExe([string]$Explicit) {
  if ($Explicit -and (Test-Path $Explicit)) { return (Resolve-Path $Explicit).Path }
  $cands = @(
    (Join-Path $PSScriptRoot 'pipa-control.exe'),
    (Join-Path $PSScriptRoot 'ARM64\Release\pipa-control.exe'),
    (Join-Path $InstallDir 'pipa-control.exe')
  )
  foreach ($c in $cands) {
    if (Test-Path $c) { return (Resolve-Path $c).Path }
  }
  return $null
}

if ($Action -eq 'Status') {
  $installed = Join-Path $InstallDir 'pipa-control.exe'
  Write-Host ("Installed binary : {0}" -f ($(if (Test-Path $installed) { $installed } else { '(not installed)' })))
  $runVal = (Get-ItemProperty -Path $runRegPath -Name $runValueName -ErrorAction SilentlyContinue).$runValueName
  Write-Host ("HKCU Run entry   : {0}" -f ($(if ($runVal) { $runVal } else { '(none)' })))
  $task = Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
  Write-Host ("Scheduled task   : {0}" -f ($(if ($task) { "$($task.TaskName) ($($task.State))" } else { '(none)' })))
  $proc = Get-Process -Name 'pipa-control' -ErrorAction SilentlyContinue
  Write-Host ("Running process  : {0}" -f ($(if ($proc) { "PID $($proc.Id -join ', ')" } else { '(not running)' })))
  return
}

if ($Action -eq 'Uninstall') {
  Get-Process -Name 'pipa-control' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
  Remove-ItemProperty -Path $runRegPath -Name $runValueName -ErrorAction SilentlyContinue
  Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
  if (Test-Path $InstallDir) {
    Remove-Item -Path $InstallDir -Recurse -Force -ErrorAction SilentlyContinue
  }
  Write-Host 'Uninstalled pipa-control.' -ForegroundColor Green
  return
}

# Install
$src = Find-ControlExe $ExePath
if (-not $src) {
  throw 'pipa-control.exe not found. Build tools\pipa-control\pipa-control.vcxproj (Release|ARM64) or pass -ExePath.'
}

New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
$dst = Join-Path $InstallDir 'pipa-control.exe'
Get-Process -Name 'pipa-control' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Copy-Item -Path $src -Destination $dst -Force

if ($Mode -eq 'Task') {
  $act = New-ScheduledTaskAction -Execute $dst -Argument '--tray'
  $trig = New-ScheduledTaskTrigger -AtLogOn
  $prin = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType Interactive -RunLevel Highest
  $sett = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero)
  Register-ScheduledTask -TaskName $taskName -Action $act -Trigger $trig -Principal $prin -Settings $sett -Force | Out-Null
  Write-Host "Registered elevated logon task '$taskName' -> $dst" -ForegroundColor Green
} else {
  Set-ItemProperty -Path $runRegPath -Name $runValueName -Value "`"$dst`" --tray" -Type String
  Write-Host "Registered HKCU Run autostart '$runValueName' -> $dst" -ForegroundColor Green
}

Start-Process -FilePath $dst -ArgumentList '--tray'
Write-Host 'Started pipa-control in system tray.' -ForegroundColor Cyan

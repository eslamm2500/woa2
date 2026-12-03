<#
.SYNOPSIS
  Zero-dependency PowerShell tray & CLI brightness controller for Xiaomi Pad 6 (pipa)
  talking directly to ktz8866.sys (\\.\PipaBacklight).

.EXAMPLE
  .\pipa-brightness.ps1 -Get
  .\pipa-brightness.ps1 -Set 65
  .\pipa-brightness.ps1 -Step 10
  .\pipa-brightness.ps1 -Gamma 1 -RampMs 512
  .\pipa-brightness.ps1 -Tray
#>
param(
  [switch]$Get,
  [int]$Set = -1,
  [int]$Raw = -1,
  [int]$Step = 0,
  [int]$Gamma = -1,
  [int]$RampMs = -1,
  [switch]$Reload,
  [switch]$Restore,
  [switch]$Tray
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;

public static class PipaBacklightNative {
    public const uint GENERIC_READ  = 0x80000000u;
    public const uint GENERIC_WRITE = 0x40000000u;
    public const uint FILE_SHARE_READ  = 1u;
    public const uint FILE_SHARE_WRITE = 2u;
    public const uint OPEN_EXISTING = 3u;
    public const uint FILE_ATTRIBUTE_NORMAL = 0x80u;

    // CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, Func, METHOD_BUFFERED=0, Access)
    public const uint IOCTL_GET_BRIGHTNESS  = 0x00222000u; // 0x800, FILE_ANY_ACCESS
    public const uint IOCTL_SET_BRIGHTNESS  = 0x0022A004u; // 0x801, FILE_WRITE_ACCESS
    public const uint IOCTL_RELOAD_REGISTRY = 0x0022A008u; // 0x802, FILE_WRITE_ACCESS
    public const uint IOCTL_GET_CONFIG      = 0x0022200Cu; // 0x803, FILE_ANY_ACCESS
    public const uint IOCTL_SET_CONFIG      = 0x0022A010u; // 0x804, FILE_WRITE_ACCESS

    public const uint CFG_FLAG_GAMMA   = 1u;
    public const uint CFG_FLAG_RAMP_MS = 2u;
    public const uint MAX_BRIGHTNESS   = 2047u;

    [StructLayout(LayoutKind.Sequential)]
    public struct BRIGHTNESS_INFO {
        public uint Brightness;
        public uint ActiveBrightness;
        public uint MaxBrightness;
        public uint DisplayState;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct CONFIG {
        public uint GammaCurve;
        public uint RampStepMs;
        public uint RampCode;
        public uint AppliedDac;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct SET_CONFIG_INPUT {
        public uint Flags;
        public uint GammaCurve;
        public uint RampStepMs;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr CreateFile(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition,
        uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool CloseHandle(IntPtr hObject);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool DeviceIoControl(
        IntPtr hDevice, uint dwIoControlCode,
        IntPtr lpInBuffer, uint nInBufferSize,
        IntPtr lpOutBuffer, uint nOutBufferSize,
        out uint lpBytesReturned, IntPtr lpOverlapped);
}
"@

$script:RegPrefsPath = 'HKCU:\Software\woa-pipa\PipaBrightness'

function Convert-PctToRaw([int]$Pct) {
  if ($Pct -le 0) { return [uint32]0 }
  if ($Pct -ge 100) { return [uint32]2047 }
  return [uint32][Math]::Round($Pct * 2047.0 / 100.0)
}

function Convert-RawToPct([uint32]$RawVal) {
  if ($RawVal -eq 0) { return 0 }
  if ($RawVal -ge 2047) { return 100 }
  $p = [int][Math]::Round($RawVal * 100.0 / 2047.0)
  return [Math]::Max(1, [Math]::Min(100, $p))
}

function Open-PipaBacklight([bool]$Write) {
  $access = if ($Write) { [PipaBacklightNative]::GENERIC_READ -bor [PipaBacklightNative]::GENERIC_WRITE } else { [PipaBacklightNative]::GENERIC_READ }
  $h = [PipaBacklightNative]::CreateFile(
    '\\.\PipaBacklight', $access,
    ([PipaBacklightNative]::FILE_SHARE_READ -bor [PipaBacklightNative]::FILE_SHARE_WRITE),
    [IntPtr]::Zero, [PipaBacklightNative]::OPEN_EXISTING,
    [PipaBacklightNative]::FILE_ATTRIBUTE_NORMAL, [IntPtr]::Zero)
  if ($h -eq [IntPtr](-1)) {
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    throw "Failed to open \\.\PipaBacklight (Win32 error $err). Ensure ktz8866.sys is running."
  }
  return $h
}

function Get-PipaBrightness {
  $h = Open-PipaBacklight $false
  $size = [Runtime.InteropServices.Marshal]::SizeOf([type][PipaBacklightNative+BRIGHTNESS_INFO])
  $buf = [Runtime.InteropServices.Marshal]::AllocHGlobal($size)
  try {
    [uint32]$got = 0
    $ok = [PipaBacklightNative]::DeviceIoControl($h, [PipaBacklightNative]::IOCTL_GET_BRIGHTNESS, [IntPtr]::Zero, 0, $buf, [uint32]$size, [ref]$got, [IntPtr]::Zero)
    if (-not $ok) { throw "IOCTL_KTZ8866_GET_BRIGHTNESS failed ($([Runtime.InteropServices.Marshal]::GetLastWin32Error()))" }
    return [Runtime.InteropServices.Marshal]::PtrToStructure($buf, [type][PipaBacklightNative+BRIGHTNESS_INFO])
  } finally {
    [Runtime.InteropServices.Marshal]::FreeHGlobal($buf)
    [void][PipaBacklightNative]::CloseHandle($h)
  }
}

function Set-PipaBrightnessRaw([uint32]$RawVal, [bool]$SavePref = $true) {
  if ($RawVal -gt 2047) { $RawVal = 2047 }
  $h = Open-PipaBacklight $true
  $buf = [Runtime.InteropServices.Marshal]::AllocHGlobal(4)
  try {
    [Runtime.InteropServices.Marshal]::WriteInt32($buf, [int]$RawVal)
    [uint32]$got = 0
    $ok = [PipaBacklightNative]::DeviceIoControl($h, [PipaBacklightNative]::IOCTL_SET_BRIGHTNESS, $buf, 4, [IntPtr]::Zero, 0, [ref]$got, [IntPtr]::Zero)
    if (-not $ok) { throw "IOCTL_KTZ8866_SET_BRIGHTNESS failed ($([Runtime.InteropServices.Marshal]::GetLastWin32Error()))" }
  } finally {
    [Runtime.InteropServices.Marshal]::FreeHGlobal($buf)
    [void][PipaBacklightNative]::CloseHandle($h)
  }
  if ($SavePref -and $RawVal -gt 0) {
    New-Item -Path $script:RegPrefsPath -Force | Out-Null
    Set-ItemProperty -Path $script:RegPrefsPath -Name 'Brightness' -Value ([int]$RawVal) -Type DWord
  }
}

function Get-PipaConfig {
  $h = Open-PipaBacklight $false
  $size = [Runtime.InteropServices.Marshal]::SizeOf([type][PipaBacklightNative+CONFIG])
  $buf = [Runtime.InteropServices.Marshal]::AllocHGlobal($size)
  try {
    [uint32]$got = 0
    $ok = [PipaBacklightNative]::DeviceIoControl($h, [PipaBacklightNative]::IOCTL_GET_CONFIG, [IntPtr]::Zero, 0, $buf, [uint32]$size, [ref]$got, [IntPtr]::Zero)
    if (-not $ok) { return $null }
    return [Runtime.InteropServices.Marshal]::PtrToStructure($buf, [type][PipaBacklightNative+CONFIG])
  } finally {
    [Runtime.InteropServices.Marshal]::FreeHGlobal($buf)
    [void][PipaBacklightNative]::CloseHandle($h)
  }
}

function Set-PipaConfig([uint32]$Flags, [uint32]$GammaVal, [uint32]$RampVal) {
  $h = Open-PipaBacklight $true
  $inSize = [Runtime.InteropServices.Marshal]::SizeOf([type][PipaBacklightNative+SET_CONFIG_INPUT])
  $outSize = [Runtime.InteropServices.Marshal]::SizeOf([type][PipaBacklightNative+CONFIG])
  $inBuf = [Runtime.InteropServices.Marshal]::AllocHGlobal($inSize)
  $outBuf = [Runtime.InteropServices.Marshal]::AllocHGlobal($outSize)
  try {
    $inObj = New-Object PipaBacklightNative+SET_CONFIG_INPUT
    $inObj.Flags = $Flags
    $inObj.GammaCurve = $GammaVal
    $inObj.RampStepMs = $RampVal
    [Runtime.InteropServices.Marshal]::StructureToPtr($inObj, $inBuf, $false)
    [uint32]$got = 0
    $ok = [PipaBacklightNative]::DeviceIoControl($h, [PipaBacklightNative]::IOCTL_SET_CONFIG, $inBuf, [uint32]$inSize, $outBuf, [uint32]$outSize, [ref]$got, [IntPtr]::Zero)
    if (-not $ok) { throw "IOCTL_KTZ8866_SET_CONFIG failed ($([Runtime.InteropServices.Marshal]::GetLastWin32Error()))" }
    New-Item -Path $script:RegPrefsPath -Force | Out-Null
    if (($Flags -band 1) -ne 0) { Set-ItemProperty -Path $script:RegPrefsPath -Name 'GammaCurve' -Value ([int]$GammaVal) -Type DWord }
    if (($Flags -band 2) -ne 0) { Set-ItemProperty -Path $script:RegPrefsPath -Name 'RampStepMs' -Value ([int]$RampVal) -Type DWord }
    return [Runtime.InteropServices.Marshal]::PtrToStructure($outBuf, [type][PipaBacklightNative+CONFIG])
  } finally {
    [Runtime.InteropServices.Marshal]::FreeHGlobal($inBuf)
    [Runtime.InteropServices.Marshal]::FreeHGlobal($outBuf)
    [void][PipaBacklightNative]::CloseHandle($h)
  }
}

function Invoke-PipaReload {
  $h = Open-PipaBacklight $true
  try {
    [uint32]$got = 0
    $ok = [PipaBacklightNative]::DeviceIoControl($h, [PipaBacklightNative]::IOCTL_RELOAD_REGISTRY, [IntPtr]::Zero, 0, [IntPtr]::Zero, 0, [ref]$got, [IntPtr]::Zero)
    if (-not $ok) { throw "IOCTL_KTZ8866_RELOAD_REGISTRY failed ($([Runtime.InteropServices.Marshal]::GetLastWin32Error()))" }
  } finally {
    [void][PipaBacklightNative]::CloseHandle($h)
  }
}

if ($Restore) {
  if (Test-Path $script:RegPrefsPath) {
    $props = Get-ItemProperty -Path $script:RegPrefsPath
    [uint32]$flags = 0; [uint32]$g = 1; [uint32]$r = 512
    if ($null -ne $props.GammaCurve) { $flags = $flags -bor 1; $g = [uint32]$props.GammaCurve }
    if ($null -ne $props.RampStepMs) { $flags = $flags -bor 2; $r = [uint32]$props.RampStepMs }
    if ($flags -ne 0) { try { [void](Set-PipaConfig $flags $g $r) } catch {} }
    if ($null -ne $props.Brightness -and [int]$props.Brightness -gt 0) {
      Set-PipaBrightnessRaw ([uint32]$props.Brightness) $false
    }
  }
  if (-not $Tray) { return }
}

if ($Reload) {
  Invoke-PipaReload
  Write-Host 'Reloaded ktz8866 brightness/config from device registry.'
  return
}

if ($Gamma -ge 0 -or $RampMs -ge 0) {
  [uint32]$flags = 0
  [uint32]$g = if ($Gamma -gt 0) { 1 } else { 0 }
  [uint32]$r = if ($RampMs -ge 0) { [uint32][Math]::Min(32768, $RampMs) } else { 0 }
  if ($Gamma -ge 0) { $flags = $flags -bor 1 }
  if ($RampMs -ge 0) { $flags = $flags -bor 2 }
  $res = Set-PipaConfig $flags $g $r
  Write-Host ("Updated config: gamma={0} ramp={1}ms (code={2}) dac={3}/2047" -f $res.GammaCurve, $res.RampStepMs, $res.RampCode, $res.AppliedDac)
  if ($Set -lt 0 -and $Raw -lt 0 -and $Step -eq 0 -and -not $Get -and -not $Tray) { return }
}

if ($Set -ge 0) {
  $pct = [Math]::Max(0, [Math]::Min(100, $Set))
  $rawVal = Convert-PctToRaw $pct
  Set-PipaBrightnessRaw $rawVal $true
  Write-Host ("Set brightness to {0}% (raw={1}/2047)" -f $pct, $rawVal)
  return
}

if ($Raw -ge 0) {
  $rawVal = [uint32][Math]::Max(0, [Math]::Min(2047, $Raw))
  Set-PipaBrightnessRaw $rawVal $true
  Write-Host ("Set brightness to raw={0}/2047 ({1}%)" -f $rawVal, (Convert-RawToPct $rawVal))
  return
}

if ($Step -ne 0) {
  $info = Get-PipaBrightness
  $cur = if ($info.Brightness -gt 0) { Convert-RawToPct $info.Brightness } else { Convert-RawToPct $info.ActiveBrightness }
  $next = [Math]::Max(1, [Math]::Min(100, $cur + $Step))
  $rawVal = Convert-PctToRaw $next
  Set-PipaBrightnessRaw $rawVal $true
  Write-Host ("Brightness: {0}% (raw={1}/2047)" -f $next, $rawVal)
  return
}

if ($Get -or (-not $Tray -and $PSBoundParameters.Count -gt 0)) {
  $info = Get-PipaBrightness
  $stateMap = @{ 0 = 'Off'; 1 = 'On'; 2 = 'Dim' }
  $stName = if ($stateMap.ContainsKey([int]$info.DisplayState)) { $stateMap[[int]$info.DisplayState] } else { 'Unknown' }
  Write-Host ("Brightness: {0}% (raw={1}/{2}, active={3}, state={4})" -f (Convert-RawToPct $info.Brightness), $info.Brightness, $info.MaxBrightness, $info.ActiveBrightness, $stName)
  $cfg = Get-PipaConfig
  if ($cfg) {
    Write-Host ("Config:     gamma={0}, ramp={1}ms (code={2}), dac={3}/2047" -f ($(if ($cfg.GammaCurve) { 'on' } else { 'off' }), $cfg.RampStepMs, $cfg.RampCode, $cfg.AppliedDac))
  }
  return
}

# Default / -Tray mode: lightweight WinForms system tray slider
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

$notify = New-Object System.Windows.Forms.NotifyIcon
$notify.Icon = [System.Drawing.SystemIcons]::Information
$notify.Text = 'Pipa Backlight'
$notify.Visible = $true

$popup = New-Object System.Windows.Forms.Form
$popup.FormBorderStyle = 'FixedToolWindow'
$popup.ControlBox = $false
$popup.TopMost = $true
$popup.ShowInTaskbar = $false
$popup.Size = New-Object System.Drawing.Size(300, 128)
$popup.StartPosition = 'Manual'

$lbl = New-Object System.Windows.Forms.Label
$lbl.Location = New-Object System.Drawing.Point(12, 8)
$lbl.Size = New-Object System.Drawing.Size(270, 20)
$lbl.Text = 'Brightness: --%'
$popup.Controls.Add($lbl)

$slider = New-Object System.Windows.Forms.TrackBar
$slider.Location = New-Object System.Drawing.Point(8, 30)
$slider.Size = New-Object System.Drawing.Size(276, 40)
$slider.Minimum = 1
$slider.Maximum = 100
$slider.TickStyle = 'None'
$popup.Controls.Add($slider)

$chkGamma = New-Object System.Windows.Forms.CheckBox
$chkGamma.Location = New-Object System.Drawing.Point(14, 78)
$chkGamma.Size = New-Object System.Drawing.Size(260, 22)
$chkGamma.Text = 'Perceptual gamma curve (KTZ8866)'
$popup.Controls.Add($chkGamma)

$script:syncing = $false
$script:lastTick = [Environment]::TickCount

$syncUi = {
  try {
    $info = Get-PipaBrightness
    $pct = Convert-RawToPct $info.Brightness
    $script:syncing = $true
    $slider.Value = [Math]::Max(1, [Math]::Min(100, $pct))
    $lbl.Text = "Brightness: $pct% ($($info.Brightness)/2047)"
    $notify.Text = "Pipa Backlight: $pct%"
    $cfg = Get-PipaConfig
    if ($cfg) { $chkGamma.Checked = ($cfg.GammaCurve -ne 0) }
    $script:syncing = $false
  } catch {
    $lbl.Text = 'Backlight: driver offline'
    $notify.Text = 'Pipa Backlight (offline)'
  }
}

$slider.Add_Scroll({
  if ($script:syncing) { return }
  $now = [Environment]::TickCount
  if (($now - $script:lastTick) -lt 25) { return }
  $script:lastTick = $now
  $pct = $slider.Value
  $rawVal = Convert-PctToRaw $pct
  try {
    Set-PipaBrightnessRaw $rawVal $false
    $lbl.Text = "Brightness: $pct% ($rawVal/2047)"
    $notify.Text = "Pipa Backlight: $pct%"
  } catch {}
})

$slider.Add_MouseUp({
  if ($script:syncing) { return }
  try { Set-PipaBrightnessRaw (Convert-PctToRaw $slider.Value) $true } catch {}
})

$chkGamma.Add_CheckedChanged({
  if ($script:syncing) { return }
  try { [void](Set-PipaConfig 1 ($(if ($chkGamma.Checked) { 1 } else { 0 })) 0) } catch {}
})

$popup.Add_Deactivate({ $popup.Hide() })

$menu = New-Object System.Windows.Forms.ContextMenuStrip
foreach ($p in @(100, 75, 50, 25, 10, 0)) {
  $item = $menu.Items.Add($(if ($p -eq 0) { '0% (Blank)' } else { "$p%" }))
  $item.Tag = $p
  $item.Add_Click({
    param($s, $e)
    try { Set-PipaBrightnessRaw (Convert-PctToRaw ([int]$s.Tag)) ($s.Tag -gt 0); & $syncUi } catch {}
  })
}
[void]$menu.Items.Add('-')
$exitItem = $menu.Items.Add('Exit')
$exitItem.Add_Click({
  $notify.Visible = $false
  $notify.Dispose()
  [System.Windows.Forms.Application]::Exit()
})
$notify.ContextMenuStrip = $menu

$notify.Add_MouseClick({
  param($s, $e)
  if ($e.Button -eq [System.Windows.Forms.MouseButtons]::Left) {
    if ($popup.Visible) {
      $popup.Hide()
    } else {
      & $syncUi
      $pt = [System.Windows.Forms.Cursor]::Position
      $wa = [System.Windows.Forms.Screen]::FromPoint($pt).WorkingArea
      $x = [Math]::Max($wa.Left + 8, [Math]::Min($wa.Right - $popup.Width - 8, $pt.X - [int]($popup.Width / 2)))
      $y = [Math]::Max($wa.Top + 8, [Math]::Min($wa.Bottom - $popup.Height - 8, $pt.Y - $popup.Height - 12))
      $popup.Location = New-Object System.Drawing.Point($x, $y)
      $popup.Show()
      $popup.Activate()
    }
  }
})

& $syncUi
[System.Windows.Forms.Application]::Run()

# Phase 13 Wi-Fi Diagnostic & Auto-Remediation Script for Xiaomi Pad 6 (pipa) — QCA6390 (PCI\VEN_17CB&DEV_1101)
# Run elevated as Administrator directly inside Windows on the tablet (or via RUN_PHASE13_WIFI_DIAG.bat).
#
# Examples:
#   .\phase13_wifi_diag.ps1                              # Read-only full diagnostic report
#   .\phase13_wifi_diag.ps1 -Fix                         # Disable buggy NDIS offloads, flush DNS, renew DHCP, re-test
#   .\phase13_wifi_diag.ps1 -Fix -FixDns -RestartAdapter # Also set fallback DNS (1.1.1.1/8.8.8.8) if DNS fails & restart NIC
#   .\phase13_wifi_diag.ps1 -Fix -DisablePowerSave       # Also disable PCIe/NDIS adapter power-saving sleep
param(
  [switch]$Fix,
  [switch]$FixDns,
  [switch]$RestartAdapter,
  [switch]$DisablePowerSave,
  [string]$OutFile = '',
  [switch]$NoPause
)

$ErrorActionPreference = 'Continue'
$lines = New-Object System.Collections.Generic.List[string]
$findings = New-Object System.Collections.Generic.List[string]
$fixesApplied = New-Object System.Collections.Generic.List[string]

function Add-Out([string]$Text, [string]$Color = 'Gray') {
  $lines.Add($Text)
  Write-Host $Text -ForegroundColor $Color
}

function Add-Finding([string]$Severity, [string]$Message) {
  $entry = "[$Severity] $Message"
  $findings.Add($entry)
  $col = switch ($Severity) {
    'FAIL' { 'Red' }
    'WARN' { 'Yellow' }
    default { 'Green' }
  }
  Add-Out "  $entry" $col
}

function Test-IsAdmin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  $p  = New-Object Security.Principal.WindowsPrincipal($id)
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if (-not $OutFile) {
  $stamp = Get-Date -Format 'yyyyMMdd_HHmmss'
  $OutFile = "C:\woa_pipa_check\wifi_diag_$stamp.txt"
}

Add-Out '====================================================================' 'Cyan'
Add-Out '  PIPA QCA6390 WI-FI DIAGNOSTIC & AUTO-REMEDIATION (PHASE 13)' 'Cyan'
Add-Out '====================================================================' 'Cyan'
Add-Out ("Timestamp : {0}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')) 'Gray'
Add-Out ("Elevated  : {0}" -f (Test-IsAdmin)) 'Gray'
Add-Out ("Mode      : {0}" -f $(if ($Fix) { 'DIAGNOSE + AUTO-FIX' } else { 'READ-ONLY DIAGNOSTIC' })) 'Gray'

if (-not (Test-IsAdmin)) {
  Add-Finding 'WARN' 'Not running as Administrator: UEFI variable read and -Fix actions require elevation.'
}

# ----------------------------------------------------------------------
# 1. UEFI PipaPcieStatus (PCIe0 Link / PHY / Clocks / Bus1 17CB:1101)
# ----------------------------------------------------------------------
Add-Out "`n[1/8] UEFI PCIe0 Bring-Up Status (PipaPcieStatus)" 'Cyan'
if (-not ('PipaWifiDiagUefi' -as [type])) {
  Add-Type @"
using System;
using System.Runtime.InteropServices;

public static class PipaWifiDiagUefi {
  [DllImport("advapi32.dll", SetLastError=true)]
  static extern bool OpenProcessToken(IntPtr ProcessHandle, uint DesiredAccess, out IntPtr TokenHandle);
  [DllImport("advapi32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
  static extern bool LookupPrivilegeValue(string lpSystemName, string lpName, out long lpLuid);
  [DllImport("advapi32.dll", SetLastError=true)]
  static extern bool AdjustTokenPrivileges(IntPtr TokenHandle, bool DisableAllPrivileges, ref TOKEN_PRIVILEGES NewState, uint BufferLength, IntPtr PreviousState, IntPtr ReturnLength);
  [DllImport("kernel32.dll")]
  static extern IntPtr GetCurrentProcess();
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool CloseHandle(IntPtr hObject);
  [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
  static extern uint GetFirmwareEnvironmentVariableW(string lpName, string lpGuid, byte[] pBuffer, uint nSize);

  [StructLayout(LayoutKind.Sequential, Pack=4)]
  struct TOKEN_PRIVILEGES {
    public uint PrivilegeCount;
    public long Luid;
    public uint Attributes;
  }

  public static bool EnableSystemEnvironmentPrivilege(out int win32Err) {
    win32Err = 0;
    IntPtr token;
    if (!OpenProcessToken(GetCurrentProcess(), 0x0028, out token)) {
      win32Err = Marshal.GetLastWin32Error();
      return false;
    }
    try {
      TOKEN_PRIVILEGES tp = new TOKEN_PRIVILEGES();
      tp.PrivilegeCount = 1;
      tp.Attributes = 0x00000002;
      if (!LookupPrivilegeValue(null, "SeSystemEnvironmentPrivilege", out tp.Luid)) {
        win32Err = Marshal.GetLastWin32Error();
        return false;
      }
      if (!AdjustTokenPrivileges(token, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero)) {
        win32Err = Marshal.GetLastWin32Error();
        return false;
      }
      win32Err = Marshal.GetLastWin32Error();
      return (win32Err == 0);
    } finally {
      CloseHandle(token);
    }
  }

  public static byte[] ReadVar(string name, string guid, uint maxSize, out uint bytesRead, out int win32Err) {
    byte[] buf = new byte[maxSize];
    bytesRead = GetFirmwareEnvironmentVariableW(name, guid, buf, maxSize);
    win32Err = (bytesRead == 0) ? Marshal.GetLastWin32Error() : 0;
    return buf;
  }
}
"@
}

$privErr = 0
[void][PipaWifiDiagUefi]::EnableSystemEnvironmentPrivilege([ref]$privErr)
[uint32]$bytesRead = 0
[int]$readErr = 0
$raw = [PipaWifiDiagUefi]::ReadVar('PipaPcieStatus', '{7a5c3e10-6390-4c1f-9a2b-506970610001}', 64, [ref]$bytesRead, [ref]$readErr)

if ($bytesRead -ge 24) {
  $step       = [BitConverter]::ToUInt32($raw, 0)
  $phyStatus  = [BitConverter]::ToUInt32($raw, 4)
  $linkStatus = [BitConverter]::ToUInt32($raw, 8)
  $ltssm      = [BitConverter]::ToUInt32($raw, 12)
  $bus1Id     = [BitConverter]::ToUInt32($raw, 16)
  $clockErrs  = [BitConverter]::ToUInt32($raw, 20)
  $dlActive   = (($linkStatus -band 0x20000000) -ne 0)
  $linkSpeed  = (($linkStatus -shr 16) -band 0xF)
  $linkWidth  = (($linkStatus -shr 20) -band 0x3F)
  $ltssmState = ($ltssm -band 0x3F)

  Add-Out ("  Step={0} PhyStatus=0x{1:X8} LinkStatus=0x{2:X8} (DL_Active={3} Gen{4} x{5}) LTSSM=0x{6:X2} Bus1Id=0x{7:X8} ClockErrs=0x{8:X8}" -f `
    $step, $phyStatus, $linkStatus, $dlActive, $linkSpeed, $linkWidth, $ltssmState, $bus1Id, $clockErrs) 'Gray'

  if ($step -ge 7 -and $dlActive -and $bus1Id -eq 0x110117CB -and $clockErrs -eq 0) {
    Add-Finding 'PASS' 'UEFI PCIe0 link is active (QCA6390 17CB:1101 enumerated, MCFG installed).'
  } else {
    Add-Finding 'FAIL' ("UEFI PCIe0 incomplete: Step={0}, DL_Active={1}, Bus1Id=0x{2:X8}, ClockErrs=0x{3:X8}." -f $step, $dlActive, $bus1Id, $clockErrs)
  }
} else {
  Add-Finding 'WARN' ("PipaPcieStatus UEFI variable unavailable (Win32 err={0})." -f $readErr)
}

# ----------------------------------------------------------------------
# 2. pipapwr (APPS SMMU 0x1C00/0x1C01) & qcpep (LDO5A/LDO9A/LDO16A)
# ----------------------------------------------------------------------
Add-Out "`n[2/8] Platform Power & SMMU State (pipapwr / qcpep)" 'Cyan'
$wpwr = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ACPI\PIPA6390*' }
if ($wpwr) {
  foreach ($d in $wpwr) {
    Add-Out ("  {0} | Status={1} | Problem={2} | {3}" -f $d.FriendlyName, $d.Status, $d.Problem, $d.InstanceId) 'Gray'
    if ($d.Status -eq 'OK') {
      Add-Finding 'PASS' 'pipapwr (ACPI\PIPA6390) is running (APPS SMMU SID 0x1C00/0x1C01 mapped).'
    } else {
      Add-Finding 'FAIL' ("pipapwr is NOT healthy (Status={0}, Problem={1}) — PCIe0 DMA/SMMU may fault!" -f $d.Status, $d.Problem)
    }
  }
} else {
  Add-Finding 'FAIL' 'ACPI\PIPA6390 (pipapwr) not found! Boot an ACPI image built with --pipa-wpwr and install pipapwr.sys.'
}

$qcpepFound = $false
foreach ($svc in @('qcpep_8480', 'qcpep')) {
  $regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\$svc\Parameters"
  if (Test-Path $regPath) {
    $qcpepFound = $true
    $props = Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue
    $pko = if ($null -ne $props.PcieKeepOn) { [int]$props.PcieKeepOn } else { 1 }
    $w16 = if ($null -ne $props.WcnVoteLdo16a) { [int]$props.WcnVoteLdo16a } else { 1 }
    Add-Out ("  {0}: PcieKeepOn={1}, WcnVoteLdo16a={2}" -f $svc, $pko, $w16) 'Gray'
    if ($pko -eq 0 -or $w16 -eq 0) {
      Add-Finding 'WARN' ("{0} has PcieKeepOn={1}, WcnVoteLdo16a={2} — recommended both = 1 for PCIe0/QCA6390 stability." -f $svc, $pko, $w16)
    }
  }
}
if (-not $qcpepFound) {
  Add-Finding 'WARN' 'No qcpep / qcpep_8480 Parameters registry key found (using driver defaults).'
}

# ----------------------------------------------------------------------
# 3. QCA6390 PCIe Device & Windows Wi-Fi Adapter State
# ----------------------------------------------------------------------
Add-Out "`n[3/8] QCA6390 PCIe Device & NetAdapter State" 'Cyan'
$pciWifi = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like '*VEN_17CB&DEV_1101*' }
if ($pciWifi) {
  foreach ($d in $pciWifi) {
    Add-Out ("  PnP: {0} | Status={1} | Problem={2} | {3}" -f $d.FriendlyName, $d.Status, $d.Problem, $d.InstanceId) 'Gray'
    if ($d.Status -ne 'OK') {
      Add-Finding 'FAIL' ("QCA6390 PnP device error: Status={0}, Problem={1}." -f $d.Status, $d.Problem)
    } else {
      Add-Finding 'PASS' 'QCA6390 PCIe device (17CB:1101) is healthy in Device Manager.'
    }
  }
} else {
  Add-Finding 'FAIL' 'PCI\VEN_17CB&DEV_1101 not enumerated in Windows PnP.'
}

$wifiAdapters = @(Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object {
  $_.InterfaceDescription -match 'Qualcomm|QCA|FastConnect|Wi-Fi|Wireless|802\.11' -or $_.Name -match 'Wi-Fi|WLAN'
})
$adapter = $wifiAdapters | Select-Object -First 1

if (-not $adapter) {
  Add-Finding 'FAIL' 'No Wi-Fi NetAdapter found in Get-NetAdapter.'
} else {
  Add-Out ("  Adapter : {0} ({1})" -f $adapter.Name, $adapter.InterfaceDescription) 'Gray'
  Add-Out ("  Status  : {0} | LinkSpeed={1} | AdminStatus={2} | MediaConn={3}" -f $adapter.Status, $adapter.LinkSpeed, $adapter.AdminStatus, $adapter.MediaConnectionState) 'Gray'
  Add-Out ("  Driver  : {0} (v{1}, {2})" -f $adapter.DriverFileName, $adapter.DriverVersion, $adapter.DriverDate) 'Gray'
  Add-Out ("  MAC     : {0}" -f $adapter.MacAddress) 'Gray'

  # --------------------------------------------------------------------
  # 4. MAC Address Validity Check
  # --------------------------------------------------------------------
  Add-Out "`n[4/8] Wi-Fi MAC Address Validation" 'Cyan'
  $macRaw = ($adapter.MacAddress -replace '[^0-9A-Fa-f]', '').ToUpperInvariant()
  if ($macRaw.Length -ne 12) {
    Add-Finding 'FAIL' ("Unexpected MAC format: '{0}'." -f $adapter.MacAddress)
  } else {
    $firstByte = [Convert]::ToInt32($macRaw.Substring(0, 2), 16)
    $isMulticast = (($firstByte -band 0x01) -ne 0)
    $oui = $macRaw.Substring(0, 6)
    if ($macRaw -eq '000000000000' -or $macRaw -eq 'FFFFFFFFFFFF') {
      Add-Finding 'FAIL' ("Invalid Wi-Fi MAC address ({0}) — routers/DHCP will drop traffic! Stage wlan_mac.bin or set NetworkAddress." -f $adapter.MacAddress)
    } elseif ($isMulticast) {
      Add-Finding 'FAIL' ("Multicast bit set in Wi-Fi MAC ({0}) — invalid unicast station MAC!" -f $adapter.MacAddress)
    } elseif ($oui -in @('00037F', '000AF5', '020000')) {
      Add-Finding 'WARN' ("Generic/placeholder Qualcomm MAC detected ({0}). Some routers reject duplicate/placeholder MACs; consider staging persist/wlan_mac.bin." -f $adapter.MacAddress)
    } else {
      Add-Finding 'PASS' ("Valid unicast Wi-Fi MAC address: {0}" -f $adapter.MacAddress)
    }
  }

  # --------------------------------------------------------------------
  # 5. WLAN Interface & Association Details
  # --------------------------------------------------------------------
  Add-Out "`n[5/8] WLAN Association (netsh wlan show interfaces)" 'Cyan'
  (& netsh wlan show interfaces 2>&1) | ForEach-Object { Add-Out "  $_" 'Gray' }

  # --------------------------------------------------------------------
  # 6. NDIS Checksum / LSO / RSC Offloads & Power Management
  # --------------------------------------------------------------------
  Add-Out "`n[6/8] NDIS Hardware Offloads & Power Settings" 'Cyan'
  $offloadKeys = @(
    '*IPChecksumOffloadIPv4',
    '*TCPChecksumOffloadIPv4',
    '*UDPChecksumOffloadIPv4',
    '*TCPChecksumOffloadIPv6',
    '*UDPChecksumOffloadIPv6',
    '*LsoV2IPv4',
    '*LsoV2IPv6',
    '*RscIPv4',
    '*RscIPv6'
  )
  $advProps = @(Get-NetAdapterAdvancedProperty -Name $adapter.Name -ErrorAction SilentlyContinue)
  $enabledOffloads = New-Object System.Collections.Generic.List[string]
  foreach ($p in $advProps) {
    if ($p.RegistryKeyword -in $offloadKeys -or $p.DisplayName -match 'Checksum|Offload|Large Send|Coalescing|Power|MIMO|Roaming') {
      Add-Out ("  {0,-30} ({1,-28}) = {2} [reg={3}]" -f $p.DisplayName, $p.RegistryKeyword, $p.DisplayValue, $p.RegistryValue) 'Gray'
      if ($p.RegistryKeyword -in $offloadKeys -and ($p.RegistryValue -ne '0' -and $p.DisplayValue -notmatch 'Disabled')) {
        $enabledOffloads.Add($p.RegistryKeyword)
      }
    }
  }
  if ($enabledOffloads.Count -gt 0) {
    Add-Finding 'WARN' ("Hardware TCP/UDP/IP/LSO/RSC offloads enabled ({0}). With non-coherent PCIe0 (_CCA=0), buggy offloads can cause 'Connected, No Internet' (TCP/UDP drops). Run with -Fix to disable." -f ($enabledOffloads -join ', '))
  } else {
    Add-Finding 'PASS' 'NDIS hardware checksum/LSO/RSC offloads are disabled (safe for _CCA=0).'
  }

  $pm = Get-NetAdapterPowerManagement -Name $adapter.Name -ErrorAction SilentlyContinue
  if ($pm) {
    Add-Out ("  PowerMgmt: AllowComputerToTurnOffDevice={0}, WakeOnMagicPacket={1}, WakeOnPattern={2}" -f $pm.AllowComputerToTurnOffDevice, $pm.WakeOnMagicPacket, $pm.WakeOnPattern) 'Gray'
  }

  # --------------------------------------------------------------------
  # 7. IPv4 / IPv6 / DHCP / Routing / DNS / Connectivity Tests
  # --------------------------------------------------------------------
  Add-Out "`n[7/8] IP Configuration, Routing, DNS & Connectivity" 'Cyan'
  $ipCfg = Get-NetIPConfiguration -InterfaceIndex $adapter.ifIndex -ErrorAction SilentlyContinue
  $ipv4s = @(Get-NetIPAddress -InterfaceIndex $adapter.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue)
  $ipv6s = @(Get-NetIPAddress -InterfaceIndex $adapter.ifIndex -AddressFamily IPv6 -ErrorAction SilentlyContinue)
  $gw4   = $ipCfg.IPv4DefaultGateway.NextHop
  $gw6   = $ipCfg.IPv6DefaultGateway.NextHop
  $dns   = @((Get-DnsClientServerAddress -InterfaceIndex $adapter.ifIndex -ErrorAction SilentlyContinue).ServerAddresses)
  $iface = Get-NetIPInterface -InterfaceIndex $adapter.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue

  Add-Out ("  DHCP (IPv4) : {0} | Metric={1} | MTU={2}" -f $iface.Dhcp, $iface.InterfaceMetric, $iface.NlMtu) 'Gray'
  Add-Out ("  IPv4 Addr   : {0}" -f ($(if ($ipv4s) { ($ipv4s | ForEach-Object { "$($_.IPAddress)/$($_.PrefixLength) ($($_.PrefixOrigin))" }) -join ', ' } else { '<none>' }))) 'Gray'
  Add-Out ("  IPv4 GW     : {0}" -f ($(if ($gw4) { $gw4 } else { '<none>' }))) 'Gray'
  Add-Out ("  IPv6 Addr   : {0}" -f ($(if ($ipv6s) { ($ipv6s | ForEach-Object { "$($_.IPAddress)/$($_.PrefixLength)" }) -join ', ' } else { '<none>' }))) 'Gray'
  Add-Out ("  IPv6 GW     : {0}" -f ($(if ($gw6) { $gw6 } else { '<none>' }))) 'Gray'
  Add-Out ("  DNS Servers : {0}" -f ($(if ($dns) { $dns -join ', ' } else { '<none>' }))) 'Gray'

  $hasApipa = ($ipv4s | Where-Object { $_.IPAddress -like '169.254.*' }).Count -gt 0
  $hasValidV4 = ($ipv4s | Where-Object { $_.IPAddress -notlike '169.254.*' -and $_.IPAddress -ne '127.0.0.1' }).Count -gt 0
  if ($hasApipa) {
    Add-Finding 'FAIL' 'IPv4 APIPA (169.254.x.x) — DHCP lease failed! Check checksum offloads (-Fix), MAC address, or AP DHCP server.'
  } elseif (-not $hasValidV4) {
    Add-Finding 'WARN' 'No valid IPv4 address assigned.'
  } else {
    Add-Finding 'PASS' ("Valid IPv4 lease obtained (GW={0})." -f $gw4)
  }

  $gwOk = $false
  $pubIpOk = $false
  $dnsOk = $false
  $httpOk = $false

  if ($gw4) {
    $gwOk = Test-Connection -ComputerName $gw4 -Count 2 -Quiet -ErrorAction SilentlyContinue
    Add-Out ("  Ping GW ({0})        : {1}" -f $gw4, $(if ($gwOk) { 'OK' } else { 'FAIL' })) $(if ($gwOk) { 'Green' } else { 'Red' })
    if (-not $gwOk) { Add-Finding 'FAIL' ("Cannot ping IPv4 default gateway $gw4 (L2/ARP/TX/RX frame drop).") }
  }

  $pubIpOk = Test-Connection -ComputerName '1.1.1.1' -Count 2 -Quiet -ErrorAction SilentlyContinue
  if (-not $pubIpOk) {
    $pubIpOk = Test-Connection -ComputerName '8.8.8.8' -Count 2 -Quiet -ErrorAction SilentlyContinue
  }
  Add-Out ("  Ping Public IP (1.1.1.1/8.8.8.8) : {0}" -f $(if ($pubIpOk) { 'OK' } else { 'FAIL' })) $(if ($pubIpOk) { 'Green' } else { 'Red' })
  if ($gwOk -and -not $pubIpOk) {
    Add-Finding 'FAIL' 'Gateway responds to ping, but public IP (1.1.1.1/8.8.8.8) is unreachable (router/NAT or upstream issue).'
  }

  try {
    $res = Resolve-DnsName -Name 'www.msftconnecttest.com' -Type A -ErrorAction Stop
    if ($res) { $dnsOk = $true }
  } catch { $dnsOk = $false }
  Add-Out ("  DNS Resolve (msftconnecttest)    : {0}" -f $(if ($dnsOk) { 'OK' } else { 'FAIL' })) $(if ($dnsOk) { 'Green' } else { 'Red' })
  if ($pubIpOk -and -not $dnsOk) {
    Add-Finding 'FAIL' 'Public IP is reachable, but DNS resolution failed! Run with -Fix -FixDns to set 1.1.1.1 / 8.8.8.8.'
  }

  try {
    $resp = Invoke-WebRequest -Uri 'http://www.msftconnecttest.com/connecttest.txt' -UseBasicParsing -TimeoutSec 5 -ErrorAction Stop
    if ($resp.Content -match 'Microsoft Connect Test') { $httpOk = $true }
  } catch { $httpOk = $false }
  Add-Out ("  HTTP NCSI Connect Test           : {0}" -f $(if ($httpOk) { 'OK' } else { 'FAIL' })) $(if ($httpOk) { 'Green' } else { 'Red' })
  if ($dnsOk -and -not $httpOk) {
    Add-Finding 'WARN' 'DNS works, but HTTP NCSI test failed (TCP checksum offload corruption, captive portal, or firewall).'
  } elseif ($httpOk) {
    Add-Finding 'PASS' 'Full end-to-end Internet connectivity (DHCP + GW + DNS + HTTP) is working!'
  }

  # --------------------------------------------------------------------
  # Auto-Remediation (-Fix)
  # --------------------------------------------------------------------
  if ($Fix) {
    Add-Out "`n--- Applying Auto-Remediation (-Fix) ---" 'Yellow'
    if (-not (Test-IsAdmin)) {
      Add-Out '  ERROR: -Fix requires an elevated Administrator PowerShell.' 'Red'
    } else {
      # 1. Disable hardware checksum / LSO / RSC offloads
      try {
        Disable-NetAdapterChecksumOffload -Name $adapter.Name -IpIPv4 -TcpIPv4 -UdpIPv4 -TcpIPv6 -UdpIPv6 -NoRestart -ErrorAction SilentlyContinue
        Disable-NetAdapterLso -Name $adapter.Name -IPv4 -IPv6 -NoRestart -ErrorAction SilentlyContinue
        Disable-NetAdapterRsc -Name $adapter.Name -IPv4 -IPv6 -NoRestart -ErrorAction SilentlyContinue
        foreach ($kw in $offloadKeys) {
          $prop = $advProps | Where-Object { $_.RegistryKeyword -eq $kw }
          if ($prop) {
            Set-NetAdapterAdvancedProperty -Name $adapter.Name -RegistryKeyword $kw -RegistryValue '0' -NoRestart -ErrorAction SilentlyContinue
          }
        }
        $fixesApplied.Add('Disabled NDIS IPv4/IPv6 Checksum, LSOv2, and RSC hardware offloads')
        Add-Out '  [FIX] Disabled NDIS Checksum/LSO/RSC offloads.' 'Green'
      } catch {
        Add-Out ("  [WARN] Offload disable partial error: {0}" -f $_.Exception.Message) 'Yellow'
      }

      # 2. Optional power-save disable
      if ($DisablePowerSave) {
        try {
          Set-NetAdapterPowerManagement -Name $adapter.Name -AllowComputerToTurnOffDevice Disabled -NoRestart -ErrorAction SilentlyContinue
          $fixesApplied.Add('Disabled AllowComputerToTurnOffDevice on Wi-Fi adapter')
          Add-Out '  [FIX] Disabled adapter power-saving sleep.' 'Green'
        } catch {}
      }

      # 3. Restart adapter if offloads changed or explicitly requested
      if ($RestartAdapter -or $enabledOffloads.Count -gt 0 -or $DisablePowerSave) {
        Add-Out '  [FIX] Restarting Wi-Fi adapter to apply NDIS settings...' 'Yellow'
        Restart-NetAdapter -Name $adapter.Name -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 5
        $fixesApplied.Add('Restarted Wi-Fi adapter')
      }

      # 4. Flush DNS & renew DHCP
      Add-Out '  [FIX] Flushing DNS cache and renewing DHCP lease...' 'Yellow'
      & ipconfig /flushdns 2>&1 | Out-Null
      if ($hasApipa -or -not $hasValidV4 -or -not $gwOk) {
        & ipconfig /release $adapter.Name 2>&1 | Out-Null
        Start-Sleep -Seconds 1
        & ipconfig /renew $adapter.Name 2>&1 | Out-Null
        $fixesApplied.Add('Released and renewed DHCP lease')
      }

      # 5. Optional fallback DNS if DNS failed
      if ($FixDns -and -not $dnsOk) {
        Set-DnsClientServerAddress -InterfaceIndex $adapter.ifIndex -ServerAddresses @('1.1.1.1', '8.8.8.8') -ErrorAction SilentlyContinue
        & ipconfig /flushdns 2>&1 | Out-Null
        $fixesApplied.Add('Set IPv4 DNS servers to 1.1.1.1, 8.8.8.8')
        Add-Out '  [FIX] Set fallback DNS servers to 1.1.1.1, 8.8.8.8.' 'Green'
      }

      # Re-test after fix
      Start-Sleep -Seconds 3
      Add-Out '  --- Post-Fix Re-Test ---' 'Cyan'
      $postPing = Test-Connection -ComputerName '1.1.1.1' -Count 2 -Quiet -ErrorAction SilentlyContinue
      $postHttp = $false
      try {
        $r2 = Invoke-WebRequest -Uri 'http://www.msftconnecttest.com/connecttest.txt' -UseBasicParsing -TimeoutSec 5 -ErrorAction Stop
        if ($r2.Content -match 'Microsoft Connect Test') { $postHttp = $true }
      } catch {}
      Add-Out ("  Post-Fix Ping 1.1.1.1 : {0}" -f $(if ($postPing) { 'OK' } else { 'FAIL' })) $(if ($postPing) { 'Green' } else { 'Red' })
      Add-Out ("  Post-Fix HTTP NCSI    : {0}" -f $(if ($postHttp) { 'OK' } else { 'FAIL' })) $(if ($postHttp) { 'Green' } else { 'Red' })
    }
  }
}

# ----------------------------------------------------------------------
# 8. Recent System Event Log Errors (NDIS / qcwlan / pipapwr / DHCP / WLAN)
# ----------------------------------------------------------------------
Add-Out "`n[8/8] Recent System Event Log Warnings/Errors (last 20 relevant)" 'Cyan'
$evts = Get-WinEvent -FilterHashtable @{ LogName = 'System'; Level = 1, 2, 3 } -MaxEvents 200 -ErrorAction SilentlyContinue |
  Where-Object { $_.ProviderName -match 'NDIS|qcwlan|pipapwr|Tcpip|Dhcp|WLAN|Netwtw|BTHUSB|BthPort' } |
  Select-Object -First 20
if ($evts) {
  foreach ($e in $evts) {
    $msg = ($e.Message -replace '\r?\n', ' ').Trim()
    if ($msg.Length -gt 160) { $msg = $msg.Substring(0, 160) + '...' }
    Add-Out ("  [{0}] {1} (ID {2}): {3}" -f $e.TimeCreated.ToString('HH:mm:ss'), $e.ProviderName, $e.Id, $msg) 'Gray'
  }
} else {
  Add-Out '  No recent NDIS/qcwlan/pipapwr/DHCP/WLAN warnings or errors.' 'Green'
}

# ----------------------------------------------------------------------
# Summary & Save Report
# ----------------------------------------------------------------------
Add-Out "`n=====================================================================" 'Cyan'
Add-Out '  SUMMARY' 'Cyan'
Add-Out '=====================================================================' 'Cyan'
foreach ($f in $findings) {
  $col = if ($f.StartsWith('[FAIL]')) { 'Red' } elseif ($f.StartsWith('[WARN]')) { 'Yellow' } else { 'Green' }
  Add-Out "  $f" $col
}
if ($fixesApplied.Count -gt 0) {
  Add-Out "`n  Fixes Applied:" 'Cyan'
  foreach ($x in $fixesApplied) { Add-Out "   - $x" 'Green' }
}

$outDir = Split-Path -Parent $OutFile
if ($outDir) { New-Item -ItemType Directory -Force $outDir | Out-Null }
Set-Content -Path $OutFile -Encoding UTF8 -Value $lines
Write-Host "`nSaved diagnostic report to: $OutFile" -ForegroundColor Cyan

if (-not $NoPause) {
  Write-Host ''
  Read-Host 'Press Enter to close'
}

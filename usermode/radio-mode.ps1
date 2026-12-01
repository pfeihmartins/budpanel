<#
.SYNOPSIS
  Hands the Intel Bluetooth radio to the LDAC user-mode program (WinUSB) or back to Windows.

.DESCRIPTION
  melobuds fork, user-mode route: keeps Secure Boot on. No kernel driver of ours is loaded;
  in LDAC mode the radio (USB\VID_8087&PID_0026) runs the inbox Microsoft WinUSB driver
  (winusb.inf, "WinUsb Device") and BTstack drives it from user space. In Windows mode
  the Intel driver (ibtusb) is back and every Bluetooth device works again.

  While in LDAC mode Windows has no Bluetooth: Bluetooth mice, speakers and the headphones'
  microphone do not work. USB receivers (e.g. Logitech) are not affected.

  The driver the radio had before is recorded in %ProgramData%\LdacA2dp\radio-previous.json.

.PARAMETER Mode
  List (default: show the radio and the drivers Windows offers, change nothing),
  Ldac (WinUSB) or Windows (put the recorded driver back).
#>
param([ValidateSet('List', 'Ldac', 'Windows')][string] $Mode = 'List',
      [string] $HardwareId = 'USB\VID_8087&PID_0026',
      [switch] $AtNextBoot,   # Ldac: if Windows will not let go of the radio now, keep the switch for the next boot
      [switch] $Force)        # Windows: reinstall the Intel driver even if it already looks installed
$ErrorActionPreference = 'Stop'
$stateDir = Join-Path $env:ProgramData 'LdacA2dp'
$stateFile = Join-Path $stateDir 'radio-previous.json'
$winusbInf = Join-Path $env:windir 'INF\winusb.inf'

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class LdacRadio {
    [StructLayout(LayoutKind.Sequential)]
    struct SP_DEVINFO_DATA { public int cbSize; public Guid ClassGuid; public int DevInst; public IntPtr Reserved; }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct SP_DRVINFO_DATA {
        public int cbSize; public int DriverType; public UIntPtr Reserved;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Description;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string MfgName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string ProviderName;
        public long DriverDate; public ulong DriverVersion;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct SP_DEVINSTALL_PARAMS {
        public int cbSize; public int Flags; public int FlagsEx;
        public IntPtr hwndParent; public IntPtr InstallMsgHandler; public IntPtr InstallMsgHandlerContext;
        public IntPtr FileQueue; public UIntPtr ClassInstallReserved; public int Reserved;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string DriverPath;
    }

    public const int SPDIT_CLASSDRIVER = 1, SPDIT_COMPATDRIVER = 2;
    const int DI_ENUMSINGLEINF = 0x00010000;
    const int DI_FLAGSEX_ALLOWEXCLUDEDDRVS = 0x00000800;

    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr classGuid, IntPtr hwnd);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiOpenDeviceInfoW(IntPtr set, string instanceId, IntPtr hwnd, int flags, ref SP_DEVINFO_DATA data);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiGetDeviceInstallParamsW(IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DEVINSTALL_PARAMS p);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiSetDeviceInstallParamsW(IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DEVINSTALL_PARAMS p);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiBuildDriverInfoList(IntPtr set, ref SP_DEVINFO_DATA data, int type);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiEnumDriverInfoW(IntPtr set, ref SP_DEVINFO_DATA data, int type, int index, ref SP_DRVINFO_DATA drv);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiDestroyDriverInfoList(IntPtr set, ref SP_DEVINFO_DATA data, int type);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    [DllImport("newdev.dll", SetLastError = true)]
    static extern bool DiInstallDevice(IntPtr hwnd, IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DRVINFO_DATA drv, int flags, out bool needReboot);

    public class Driver { public string Description, Provider, Version; public int Type; }

    static string Ver(ulong v) {
        return string.Format("{0}.{1}.{2}.{3}", v >> 48, (v >> 32) & 0xFFFF, (v >> 16) & 0xFFFF, v & 0xFFFF);
    }

    /* type = COMPAT: drivers matching the device's IDs. type = CLASS with singleInf: every model
       of that one INF, whatever the IDs ("Have disk" in Device Manager). */
    static IntPtr Open(string instanceId, ref SP_DEVINFO_DATA dev, int type, string singleInf) {
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        if (set == new IntPtr(-1)) throw new Win32Exception();
        dev.cbSize = Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
        try {
            if (!SetupDiOpenDeviceInfoW(set, instanceId, IntPtr.Zero, 0, ref dev)) throw new Exception("SetupDiOpenDeviceInfo: " + new Win32Exception().Message + " 0x" + Marshal.GetLastWin32Error().ToString("X8"));
            if (!string.IsNullOrEmpty(singleInf)) {
                var p = new SP_DEVINSTALL_PARAMS(); p.cbSize = Marshal.SizeOf(typeof(SP_DEVINSTALL_PARAMS));
                if (!SetupDiGetDeviceInstallParamsW(set, ref dev, ref p)) { int e = Marshal.GetLastWin32Error(); throw new Exception("SetupDiGetDeviceInstallParams: 0x" + e.ToString("X8")); }
                p.Flags |= DI_ENUMSINGLEINF;
                p.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
                p.DriverPath = singleInf;
                if (!SetupDiSetDeviceInstallParamsW(set, ref dev, ref p)) { int e = Marshal.GetLastWin32Error(); throw new Exception("SetupDiSetDeviceInstallParams: 0x" + e.ToString("X8")); }
            }
            if (!SetupDiBuildDriverInfoList(set, ref dev, type)) { int e = Marshal.GetLastWin32Error(); throw new Exception("SetupDiBuildDriverInfoList: 0x" + e.ToString("X8")); }
        } catch { SetupDiDestroyDeviceInfoList(set); throw; }
        return set;
    }

    public static List<Driver> Candidates(string instanceId, int type, string singleInf) {
        var list = new List<Driver>();
        var dev = new SP_DEVINFO_DATA();
        IntPtr set = Open(instanceId, ref dev, type, singleInf);
        try {
            for (int i = 0; ; i++) {
                var d = new SP_DRVINFO_DATA(); d.cbSize = Marshal.SizeOf(typeof(SP_DRVINFO_DATA));
                if (!SetupDiEnumDriverInfoW(set, ref dev, type, i, ref d)) break;
                list.Add(new Driver { Description = d.Description, Provider = d.ProviderName, Version = Ver(d.DriverVersion), Type = type });
            }
        } finally { SetupDiDestroyDriverInfoList(set, ref dev, type); SetupDiDestroyDeviceInfoList(set); }
        return list;
    }

    /* Installs the first driver of the list whose provider (and version, if given) match. */
    public static bool Install(string instanceId, int type, string singleInf, string provider, string version) {
        var dev = new SP_DEVINFO_DATA();
        IntPtr set = Open(instanceId, ref dev, type, singleInf);
        try {
            for (int i = 0; ; i++) {
                var d = new SP_DRVINFO_DATA(); d.cbSize = Marshal.SizeOf(typeof(SP_DRVINFO_DATA));
                if (!SetupDiEnumDriverInfoW(set, ref dev, type, i, ref d)) break;
                if (!string.IsNullOrEmpty(provider) && !string.Equals(d.ProviderName, provider, StringComparison.OrdinalIgnoreCase)) continue;
                if (!string.IsNullOrEmpty(version) && Ver(d.DriverVersion) != version) continue;   /* PowerShell passes $null as "" */
                bool reboot;
                if (!DiInstallDevice(IntPtr.Zero, set, ref dev, ref d, 0, out reboot)) throw new Win32Exception();
                return reboot;
            }
            throw new Exception("no matching driver for " + instanceId);
        } finally { SetupDiDestroyDriverInfoList(set, ref dev, type); SetupDiDestroyDeviceInfoList(set); }
    }
}
'@

function Get-Prop($id, $key) { (Get-PnpDeviceProperty -InstanceId $id -KeyName $key -ErrorAction SilentlyContinue).Data }

$radio = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like "$HardwareId\*" })
if ($radio.Count -ne 1) { throw "Expected one radio $HardwareId, found $($radio.Count)." }
$id = $radio[0].InstanceId
$service = Get-Prop $id 'DEVPKEY_Device_Service'
$nowLdac = $service -eq 'WinUSB'

if ($Mode -eq 'List') {
    "Radio: $($radio[0].FriendlyName)  [$id]"
    "  mode now: $(if ($nowLdac) { 'LDAC (WinUSB)' } else { 'Windows' })"
    "  driver:   {0} | {1} | {2} | {3} | service {4}" -f (Get-Prop $id 'DEVPKEY_Device_DriverDesc'), (Get-Prop $id 'DEVPKEY_Device_DriverProvider'), (Get-Prop $id 'DEVPKEY_Device_DriverVersion'), (Get-Prop $id 'DEVPKEY_Device_DriverInfPath'), $service
    # A compatible-driver search over all INFs fails with ERROR_NO_INF on this radio,
    # so both lists are built from one INF each.
    $curInf = Join-Path $env:windir ('INF\' + (Get-Prop $id 'DEVPKEY_Device_DriverInfPath'))
    if (-not $nowLdac) {
        "  from ${curInf} (to come back):"
        foreach ($c in [LdacRadio]::Candidates($id, [LdacRadio]::SPDIT_COMPATDRIVER, $curInf)) { "    {0} | {1} | {2}" -f $c.Description, $c.Provider, $c.Version }
    }
    $ourInf = Join-Path $PSScriptRoot 'winusb-intel\IntelBtWinUsb.inf'
    "  from ${ourInf} (LDAC mode):"
    foreach ($c in [LdacRadio]::Candidates($id, [LdacRadio]::SPDIT_COMPATDRIVER, $ourInf)) { "    {0} | {1} | {2}" -f $c.Description, $c.Provider, $c.Version }
    return
}

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }

function Get-ConnectedBluetooth {
    Get-PnpDevice -Class Bluetooth -PresentOnly | Where-Object { $_.InstanceId -match '^BTHENUM\\DEV_|^BTHLE\\DEV_' } |
        Where-Object { (Get-Prop $_.InstanceId '{83DA6326-97A6-4088-9453-A1923F573B29} 15') -eq $true } |
        Select-Object -ExpandProperty FriendlyName -Unique
}

# The switch removes the Bluetooth stack under the radio. A device in use (the headphones'
# audio endpoint is held open by the audio engine and enhancers such as FxSound) vetoes
# that, and Windows only marks the radio "restart required" while the old driver keeps
# running. So nothing may be connected, and a vetoed switch is undone at once.
function Test-SwitchApplied($expectService) {
    $flags = [int64](Get-Prop $id 'DEVPKEY_Device_DevNodeStatus')
    $svc = Get-Prop $id 'DEVPKEY_Device_Service'
    return ($svc -eq $expectService) -and (($flags -band 0x00000100) -eq 0)   # DN_NEED_RESTART (0x100) clear
}
function Get-LastVeto {
    $line = Get-Content (Join-Path $env:windir 'INF\setupapi.dev.log') -Tail 300 -ErrorAction SilentlyContinue |
        Select-String 'was vetoed by' | Select-Object -Last 1
    if ($line) { $line.Line.Trim() } else { '(no veto line in setupapi.dev.log)' }
}

if ($Mode -eq 'Ldac') {
    if ($nowLdac) { 'The radio is already in LDAC mode.'; return }
    $offloadOn = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'INTELAUDIO\*LINKTYPE_03*' -and $_.Status -eq 'OK' }).Count -gt 0
    $busy = @(Get-ConnectedBluetooth)
    if ($busy.Count -and $offloadOn -and -not $AtNextBoot) {
        throw "Disconnect these first (headphones in their case, devices off): $($busy -join ', '). Windows cannot hand the radio over while they are connected."
    }
    New-Item -ItemType Directory -Force $stateDir | Out-Null
    [pscustomobject]@{
        InstanceId = $id; Provider = Get-Prop $id 'DEVPKEY_Device_DriverProvider'
        Version = Get-Prop $id 'DEVPKEY_Device_DriverVersion'; Inf = Get-Prop $id 'DEVPKEY_Device_DriverInfPath'
        Description = Get-Prop $id 'DEVPKEY_Device_DriverDesc'
    } | ConvertTo-Json | Set-Content $stateFile -Encoding UTF8    # recorded before anything changes
    'Handing the radio to WinUSB (Windows Bluetooth stops until -Mode Windows)...'
    # winusb.inf itself is filtered out (class USBDevice vs the radio's Bluetooth class), so
    # the radio gets our one-line package that includes it (winusb-intel\, signed by
    # sign-winusb-inf.ps1).
    $ourInf = Join-Path $PSScriptRoot 'winusb-intel\IntelBtWinUsb.inf'
    if (-not (Test-Path (Join-Path $PSScriptRoot 'winusb-intel\IntelBtWinUsb.cat'))) { throw 'Run winusb-intel\sign-winusb-inf.ps1 first.' }
    # The Bluetooth stack under the radio cannot be removed while Windows runs: even with the
    # headphones disconnected and the audio services stopped, their A2DP devnode stays open
    # in the kernel (Intel Smart Sound Bluetooth audio offload), which vetoes the switch
    # (setupapi.dev.log: PNP_VetoOutstandingOpen). So entering LDAC mode takes a restart:
    # with -AtNextBoot the new driver stays recorded and the radio comes up on WinUSB, with
    # no stack on top, at the next boot. Leaving LDAC mode needs no restart.
    # With the offload off (offload-mode.ps1 -Mode Off) only the audio engine holds the
    # headphones' A2DP endpoint: pausing the audio services for the switch releases it, so the
    # radio changes hands live, connected devices included (they simply drop).
    if (-not $offloadOn) {
        'Pausing Windows audio for the switch...'
        Stop-Service AudioEndpointBuilder -Force   # Audiosrv depends on it and stops too
    }
    try {
        # DiInstallDevice is synchronous: the device has restarted (or been vetoed) when it returns
        $reboot = [LdacRadio]::Install($id, [LdacRadio]::SPDIT_COMPATDRIVER, $ourInf, 'melobuds-ldac (local)', $null)
        for ($i = 0; $i -lt 10 -and -not (Test-SwitchApplied 'WINUSB'); $i++) { Start-Sleep -Milliseconds 200 }
    } finally {
        if (-not $offloadOn) { Start-Service Audiosrv; 'Windows audio running again.' }
    }
    if (-not (Test-SwitchApplied 'WINUSB')) {
        if ($AtNextBoot) {
            Write-Host 'LDAC mode is set for the next boot: restart Windows. Until then the radio keeps working on the Intel driver.' -ForegroundColor Yellow
            Write-Host 'To cancel before restarting: radio-mode.ps1 -Mode Windows -Force'
            return
        }
        $veto = Get-LastVeto
        $s = Get-Content $stateFile -Raw | ConvertFrom-Json
        [void][LdacRadio]::Install($id, [LdacRadio]::SPDIT_COMPATDRIVER, (Join-Path $env:windir ('INF\' + $s.Inf)), $s.Provider, $s.Version)
        throw "Windows did not hand the radio over (still on the Intel driver), so the switch was undone; use -AtNextBoot and restart. $veto"
    }
    $reboot = $false
} else {
    # -Force: also when the registry already says Intel/BTHUSB, e.g. to cancel a pending -AtNextBoot
    if (-not $nowLdac -and -not $Force) { 'The radio is already in Windows mode.'; return }
    if (-not (Test-Path $stateFile)) { throw "No record in ${stateFile}: reinstall the Intel driver from Device Manager (Update driver > Browse > Let me pick)." }
    $s = Get-Content $stateFile -Raw | ConvertFrom-Json
    "Giving the radio back to $($s.Description) $($s.Version)..."
    $reboot = [LdacRadio]::Install($id, [LdacRadio]::SPDIT_COMPATDRIVER, (Join-Path $env:windir ('INF\' + $s.Inf)), $s.Provider, $s.Version)
}
"Now: service $(Get-Prop $id 'DEVPKEY_Device_Service'), status $((Get-PnpDevice -InstanceId $id).Status)"
if ($reboot) { Write-Warning 'Windows asks for a restart to finish.' }

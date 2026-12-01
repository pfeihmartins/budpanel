<#
.SYNOPSIS
  Puts the LdacA2dp driver on the Bluetooth devnodes of ONE pair of headphones
  (A2DP 110B, AVRCP 110E, AVRCP target 110C), or puts the previous drivers back.

.DESCRIPTION
  melobuds fork. Headphones such as the QCY MeloBuds Pro publish no DeviceID
  record, so their only hardware ID is BTHENUM\{uuid}_LOCALMFG&0002, which every
  sink on an Intel radio shares. A wildcard INF would take all of them; instead
  the package is only staged (pnputil /add-driver) and this script forces it onto
  the devnodes of one Bluetooth address with DiInstallDevice. The driver each
  devnode had before is recorded in %ProgramData%\LdacA2dp\previous-drivers.json
  so -Restore can put exactly that one back.

.PARAMETER Address
  Bluetooth address, e.g. AA:BB:CC:DD:EE:FF. Default: the paired device whose
  name matches -Name.

.PARAMETER Name
  Name to look for when -Address is not given. Default: MeloBuds.

.PARAMETER Restore
  Put the recorded previous drivers back instead.

.PARAMETER List
  Only show the devnodes and the drivers Windows offers for them. Changes nothing
  and does not need administrator rights.
#>
param(
    [string] $Address,
    [string] $Name = 'MeloBuds',
    [switch] $Restore,
    [switch] $List
)
$ErrorActionPreference = 'Stop'
$Provider = 'LDAC A2DP Project'           # ManufacturerName/Provider in LdacA2dp.inf
$stateDir = Join-Path $env:ProgramData 'LdacA2dp'
$stateFile = Join-Path $stateDir 'previous-drivers.json'

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class LdacBind {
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

    const int SPDIT_COMPATDRIVER = 2;

    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr classGuid, IntPtr hwnd);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiOpenDeviceInfoW(IntPtr set, string instanceId, IntPtr hwnd, int flags, ref SP_DEVINFO_DATA data);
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

    public class Driver { public string Description, Provider, Manufacturer; public string Version; public int Index; }

    static string Ver(ulong v) {
        return string.Format("{0}.{1}.{2}.{3}", v >> 48, (v >> 32) & 0xFFFF, (v >> 16) & 0xFFFF, v & 0xFFFF);
    }

    static IntPtr Open(string instanceId, ref SP_DEVINFO_DATA dev) {
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        if (set == new IntPtr(-1)) throw new Win32Exception();
        dev.cbSize = Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
        if (!SetupDiOpenDeviceInfoW(set, instanceId, IntPtr.Zero, 0, ref dev)) {
            int e = Marshal.GetLastWin32Error(); SetupDiDestroyDeviceInfoList(set); throw new Win32Exception(e);
        }
        if (!SetupDiBuildDriverInfoList(set, ref dev, SPDIT_COMPATDRIVER)) {
            int e = Marshal.GetLastWin32Error(); SetupDiDestroyDeviceInfoList(set); throw new Win32Exception(e);
        }
        return set;
    }

    /* The drivers Windows considers compatible with this devnode (driver store + inbox). */
    public static List<Driver> Candidates(string instanceId) {
        var list = new List<Driver>();
        var dev = new SP_DEVINFO_DATA();
        IntPtr set = Open(instanceId, ref dev);
        try {
            for (int i = 0; ; i++) {
                var d = new SP_DRVINFO_DATA(); d.cbSize = Marshal.SizeOf(typeof(SP_DRVINFO_DATA));
                if (!SetupDiEnumDriverInfoW(set, ref dev, SPDIT_COMPATDRIVER, i, ref d)) break;
                list.Add(new Driver { Description = d.Description, Provider = d.ProviderName, Manufacturer = d.MfgName,
                                      Version = Ver(d.DriverVersion), Index = i });
            }
        } finally { SetupDiDestroyDriverInfoList(set, ref dev, SPDIT_COMPATDRIVER); SetupDiDestroyDeviceInfoList(set); }
        return list;
    }

    /* Installs the compatible driver with this provider (and version, if given) on the devnode.
       Matches the version, not the description: DEVPKEY_Device_DriverDesc is stored in
       English while the driver list comes localized. */
    public static bool Install(string instanceId, string provider, string version) {
        var dev = new SP_DEVINFO_DATA();
        IntPtr set = Open(instanceId, ref dev);
        try {
            for (int i = 0; ; i++) {
                var d = new SP_DRVINFO_DATA(); d.cbSize = Marshal.SizeOf(typeof(SP_DRVINFO_DATA));
                if (!SetupDiEnumDriverInfoW(set, ref dev, SPDIT_COMPATDRIVER, i, ref d)) break;
                if (!string.Equals(d.ProviderName, provider, StringComparison.OrdinalIgnoreCase)) continue;
                if (!string.IsNullOrEmpty(version) && Ver(d.DriverVersion) != version) continue;   /* PowerShell passes $null as "" */
                bool reboot;
                if (!DiInstallDevice(IntPtr.Zero, set, ref dev, ref d, 0, out reboot)) throw new Win32Exception();
                return reboot;
            }
            throw new Exception("no compatible driver from '" + provider + "'" + (!string.IsNullOrEmpty(version) ? " version " + version : "") + " for " + instanceId);
        } finally { SetupDiDestroyDriverInfoList(set, ref dev, SPDIT_COMPATDRIVER); SetupDiDestroyDeviceInfoList(set); }
    }
}
'@

function Get-Prop($id, $key) { (Get-PnpDeviceProperty -InstanceId $id -KeyName $key -ErrorAction SilentlyContinue).Data }

# ---- which headphones -------------------------------------------------------------
if ($Address) {
    $hex = ($Address -replace '[^0-9A-Fa-f]', '').ToUpper()
    if ($hex.Length -ne 12) { throw "Invalid Bluetooth address: $Address" }
} else {
    $dev = @(Get-PnpDevice -Class Bluetooth -PresentOnly | Where-Object {
        $_.InstanceId -match '^BTHENUM\\DEV_([0-9A-F]{12})\\' -and $_.FriendlyName -like "*$Name*" })
    if ($dev.Count -eq 0) { throw "No paired Bluetooth device named '*$Name*'. Pair the headphones or pass -Address." }
    if ($dev.Count -gt 1) { throw "Several devices match '*$Name*': $($dev.FriendlyName -join ', '). Pass -Address." }
    $null = $dev[0].InstanceId -match '^BTHENUM\\DEV_([0-9A-F]{12})\\'
    $hex = $Matches[1]
    Write-Host "Headphones: $($dev[0].FriendlyName)"
}
$mac = ($hex -split '(..)' | Where-Object { $_ }) -join ':'

$nodes = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match "^BTHENUM\\\{0000110[BCE]-[^\\]+\\[^\\]*[&_]${hex}_C0+$" } |
    Sort-Object InstanceId)
if ($nodes.Count -eq 0) { throw "No A2DP/AVRCP devnodes for $mac. Are the headphones paired?" }

function Get-Role($id) {
    if ($id -match '^BTHENUM\\\{0000110B') { 'A2DP' } elseif ($id -match '^BTHENUM\\\{0000110E') { 'AVRCP' } else { 'AVRCP target' }
}

# ---- list only ---------------------------------------------------------------------------
if ($List) {
    Write-Host "Devnodes of $mac"
    foreach ($n in $nodes) {
        $id = $n.InstanceId
        ''
        "[{0}] {1}" -f (Get-Role $id), $id
        "    now: {0} ({1}, {2})" -f (Get-Prop $id 'DEVPKEY_Device_DriverDesc'), (Get-Prop $id 'DEVPKEY_Device_DriverProvider'), (Get-Prop $id 'DEVPKEY_Device_DriverInfPath')
        foreach ($c in [LdacBind]::Candidates($id)) { "    can take: {0} | {1} | {2}" -f $c.Description, $c.Provider, $c.Version }
    }
    return
}

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }

$reboot = $false

# ---- restore ------------------------------------------------------------------------------
if ($Restore) {
    if (-not (Test-Path $stateFile)) { throw "Nothing recorded in $stateFile. uninstall.ps1 removes the driver package, which also puts the Windows drivers back." }
    $saved = @(Get-Content $stateFile -Raw | ConvertFrom-Json)
    foreach ($s in $saved | Where-Object { $_.Address -eq $hex }) {
        if (-not ($nodes.InstanceId -contains $s.InstanceId)) { Write-Warning "Not present now: $($s.InstanceId)"; continue }
        Write-Host ("Restoring [{0}] {1} -> {2} {3}" -f (Get-Role $s.InstanceId), $s.InstanceId, $s.Description, $s.Version)
        if ([LdacBind]::Install($s.InstanceId, $s.Provider, $s.Version)) { $reboot = $true }
    }
    $rest = @($saved | Where-Object { $_.Address -ne $hex })
    if ($rest.Count) { ConvertTo-Json @($rest) | Set-Content $stateFile -Encoding UTF8 } else { Remove-Item $stateFile }
    if ($reboot) { Write-Warning 'Windows asks for a restart to finish.' }
    return
}

# ---- bind ---------------------------------------------------------------------------------
$saved = @()
if (Test-Path $stateFile) { $saved = @(Get-Content $stateFile -Raw | ConvertFrom-Json) }
foreach ($n in $nodes) {
    $id = $n.InstanceId
    $prov = Get-Prop $id 'DEVPKEY_Device_DriverProvider'
    if ($prov -eq $Provider) { Write-Host "Already on LdacA2dp: $id"; continue }
    if (-not ($saved | Where-Object { $_.InstanceId -eq $id })) {
        $saved += [pscustomobject]@{
            Address = $hex; InstanceId = $id; Provider = $prov
            Description = Get-Prop $id 'DEVPKEY_Device_DriverDesc'; Inf = Get-Prop $id 'DEVPKEY_Device_DriverInfPath'
            Version = Get-Prop $id 'DEVPKEY_Device_DriverVersion'
        }
    }
}
New-Item -ItemType Directory -Force $stateDir | Out-Null
ConvertTo-Json @($saved) | Set-Content $stateFile -Encoding UTF8   # recorded before anything changes

foreach ($n in $nodes) {
    $id = $n.InstanceId
    if ((Get-Prop $id 'DEVPKEY_Device_DriverProvider') -eq $Provider) { continue }
    Write-Host ("Binding [{0}] {1}" -f (Get-Role $id), $id)
    if ([LdacBind]::Install($id, $Provider, $null)) { $reboot = $true }
}
if ($reboot) { Write-Warning 'Windows asks for a restart to finish.' }
Write-Host "Done. Previous drivers recorded in $stateFile (bind-device.ps1 -Restore puts them back)."

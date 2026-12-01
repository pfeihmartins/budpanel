<#
.SYNOPSIS
  Plays the system audio in LDAC to the MeloBuds while the radio is in LDAC mode.

.DESCRIPTION
  melobuds fork, user-mode route. Run as administrator.

  -Start  (radio already on WinUSB: radio-mode.ps1 -Mode Ldac -AtNextBoot + restart)
    1. remembers the default playback device and makes "FxSound Audio Enhancer" the default:
       a virtual endpoint (signed driver, already installed) that plays nowhere by itself;
    2. closes the FxSound app, which would otherwise pass that audio on to the speakers;
    3. starts ldacsvc-bt as LocalSystem (temporary scheduled task, so the Windows pairing of
       the headphones is reused): loopback of the FxSound endpoint -> resampler -> LDAC 96 kHz.
  -Stop
    stops ldacsvc-bt, gives the default device back, reopens FxSound if it was running and,
    with -Radio, hands the radio back to Windows (no restart needed).
  -Status
    shows the radio mode, the default device and whether ldacsvc-bt runs.
#>
param([switch] $Start, [switch] $Stop, [switch] $Status, [switch] $Radio,
      [string] $Address = $(Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Devices' -ErrorAction SilentlyContinue | Where-Object { $n = (Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue).Name; $n -and [Text.Encoding]::UTF8.GetString($n) -match 'MeloBuds|QCY' } | Select-Object -First 1 | ForEach-Object { ($_.PSChildName -replace '(..)(?!$)', '$1:').ToUpper() }), [string] $Endpoint = 'FxSound')
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot
$build = Join-Path $repo 'build'
$exe = Join-Path $build 'cmake\ldacsvc-bt.exe'
$fw = Join-Path $build 'firmware'
$stateDir = Join-Path $env:ProgramData 'LdacA2dp'
$stateFile = Join-Path $stateDir 'session-state.json'
$task = 'melobuds-ldac-session'

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace LdacAudio {
    [ComImport, Guid("f8679f50-850a-41cf-9c72-430f290290c8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPolicyConfig {
        [PreserveSig] int GetMixFormat([MarshalAs(UnmanagedType.LPWStr)] string id, out IntPtr f);
        [PreserveSig] int GetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id, int d, out IntPtr f);
        [PreserveSig] int ResetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id);
        [PreserveSig] int SetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr a, IntPtr b);
        [PreserveSig] int GetProcessingPeriod([MarshalAs(UnmanagedType.LPWStr)] string id, int d, out long a, out long b);
        [PreserveSig] int SetProcessingPeriod([MarshalAs(UnmanagedType.LPWStr)] string id, ref long a);
        [PreserveSig] int GetShareMode([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr m);
        [PreserveSig] int SetShareMode([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr m);
        [PreserveSig] int GetPropertyValue([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr k, IntPtr v);
        [PreserveSig] int SetPropertyValue([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr k, IntPtr v);
        [PreserveSig] int SetDefaultEndpoint([MarshalAs(UnmanagedType.LPWStr)] string id, int role);
        [PreserveSig] int SetEndpointVisibility([MarshalAs(UnmanagedType.LPWStr)] string id, int visible);
    }
    [ComImport, Guid("870af99c-171d-4f9e-af0d-e63df40c2bc9")] class CPolicyConfigClient { }

    [Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDevice {
        [PreserveSig] int Activate(ref Guid iid, int ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o);
        [PreserveSig] int OpenPropertyStore(int access, out IPropertyStore s);
        [PreserveSig] int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id);
        [PreserveSig] int GetState(out int state);
    }
    [Guid("886d8eeb-8cf2-4446-8d02-cdba1dbdcf99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPropertyStore { int GetCount(out int c); int GetAt(int i, out PK k); int GetValue(ref PK k, out PV v); }
    [StructLayout(LayoutKind.Sequential)] struct PK { public Guid f; public int p; }
    [StructLayout(LayoutKind.Explicit)] struct PV { [FieldOffset(0)] public short vt; [FieldOffset(8)] public IntPtr p; }
    [Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceCollection { int GetCount(out uint c); int Item(uint i, out IMMDevice d); }
    [Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceEnumerator {
        int EnumAudioEndpoints(int flow, int mask, out IMMDeviceCollection c);
        [PreserveSig] int GetDefaultAudioEndpoint(int flow, int role, out IMMDevice d);
    }
    [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDeviceEnumerator { }

    public class Ep { public string Id, Name; }

    public static class Audio {
        static string Name(IMMDevice d) {
            IPropertyStore s; d.OpenPropertyStore(0, out s);
            var k = new PK { f = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), p = 14 }; PV v; s.GetValue(ref k, out v);
            return Marshal.PtrToStringUni(v.p);
        }
        public static List<Ep> Render() {
            var en = (IMMDeviceEnumerator)new MMDeviceEnumerator(); IMMDeviceCollection c; en.EnumAudioEndpoints(0, 1, out c);
            uint n; c.GetCount(out n); var list = new List<Ep>();
            for (uint i = 0; i < n; i++) { IMMDevice d; c.Item(i, out d); string id; d.GetId(out id); list.Add(new Ep { Id = id, Name = Name(d) }); }
            return list;
        }
        public static Ep Default() {
            var en = (IMMDeviceEnumerator)new MMDeviceEnumerator(); IMMDevice d;
            if (en.GetDefaultAudioEndpoint(0, 1, out d) != 0 || d == null) return null;   // render, multimedia
            string id; d.GetId(out id); return new Ep { Id = id, Name = Name(d) };
        }
        public static void SetDefault(string id) {
            var pc = (IPolicyConfig)new CPolicyConfigClient();
            for (int role = 0; role < 3; role++) {   // console, multimedia, communications
                int hr = pc.SetDefaultEndpoint(id, role);
                if (hr != 0) throw new Exception(string.Format("SetDefaultEndpoint failed (0x{0:X8})", hr));
            }
        }
    }
}
'@

function Get-RadioOnWinUsb {
    $r = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_8087&PID_0026\*'
    $flags = [int64](Get-PnpDeviceProperty -InstanceId $r.InstanceId -KeyName DEVPKEY_Device_DevNodeStatus).Data
    ((Get-PnpDeviceProperty -InstanceId $r.InstanceId -KeyName DEVPKEY_Device_Service).Data -eq 'WINUSB') -and -not ($flags -band 0x100)
}

function Assert-Admin {
    $p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }
}

if ($Status -or (-not $Start -and -not $Stop)) {
    "radio in LDAC mode : $(Get-RadioOnWinUsb)"
    "default playback   : $(([LdacAudio.Audio]::Default()).Name)"
    "ldacsvc-bt running : $([bool](Get-Process ldacsvc-bt -ErrorAction SilentlyContinue))"
    if (Test-Path $stateFile) { "saved state        : $(Get-Content $stateFile -Raw)" }
    return
}

Assert-Admin

if ($Start) {
    if (-not (Get-RadioOnWinUsb)) { throw 'The radio is not in LDAC mode: radio-mode.ps1 -Mode Ldac -AtNextBoot, then restart.' }
    if (Get-Process ldacsvc-bt -ErrorAction SilentlyContinue) { throw 'ldacsvc-bt already runs: -Stop first.' }
    $fx = [LdacAudio.Audio]::Render() | Where-Object { $_.Name -like "*$Endpoint*" } | Select-Object -First 1
    if (-not $fx) { throw "No playback device matching '$Endpoint'." }
    $prev = [LdacAudio.Audio]::Default()
    $fxApp = Get-Process FxSound -ErrorAction SilentlyContinue | Select-Object -First 1
    New-Item -ItemType Directory -Force $stateDir | Out-Null
    [pscustomobject]@{
        PreviousDefaultId = $prev.Id; PreviousDefaultName = $prev.Name
        FxSoundWasRunning = [bool]$fxApp; FxSoundPath = if ($fxApp) { $fxApp.Path } else { $null }
    } | ConvertTo-Json | Set-Content $stateFile -Encoding UTF8          # recorded before anything changes

    if ($fxApp) { 'Closing the FxSound app (it would play the audio on the speakers too)'; $fxApp | Stop-Process -Force }
    "Default playback: $($prev.Name) -> $($fx.Name)"
    [LdacAudio.Audio]::SetDefault($fx.Id)

    $log = Join-Path $build ("session-{0}.log" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
    $wrapper = Join-Path $build 'session-run.cmd'
    "@echo off`r`n`"$exe`" --sink btstack --address $Address --source `"loopback:$Endpoint`" --firmware `"$fw`" > `"$log`" 2>&1" |
        Set-Content $wrapper -Encoding ASCII
    schtasks /create /tn $task /tr "cmd /c `"$wrapper`"" /sc once /st 23:59 /ru SYSTEM /rl HIGHEST /f | Out-Null
    schtasks /run /tn $task | Out-Null
    "LDAC session started (log: $log). Play anything: it goes to the MeloBuds in LDAC. Stop: ldac-session.ps1 -Stop"
    Start-Sleep -Seconds 8
    if (Test-Path $log) { Get-Content $log | Select-Object -Last 8 }
    return
}

if ($Stop) {
    schtasks /end /tn $task 2>$null | Out-Null
    Get-Process ldacsvc-bt -ErrorAction SilentlyContinue | Stop-Process -Force
    schtasks /delete /tn $task /f 2>$null | Out-Null
    'ldacsvc-bt stopped'
    if (Test-Path $stateFile) {
        $s = Get-Content $stateFile -Raw | ConvertFrom-Json
        if ($s.PreviousDefaultId -and ([LdacAudio.Audio]::Render() | Where-Object Id -eq $s.PreviousDefaultId)) {
            [LdacAudio.Audio]::SetDefault($s.PreviousDefaultId); "Default playback back to $($s.PreviousDefaultName)"
        } else { "Previous default ($($s.PreviousDefaultName)) is not available now: it comes back with the Windows radio." }
        if ($s.FxSoundWasRunning -and $s.FxSoundPath -and -not (Get-Process FxSound -ErrorAction SilentlyContinue)) {
            # through Explorer, so FxSound runs as the user and not elevated
            Start-Process explorer.exe -ArgumentList "`"$($s.FxSoundPath)`""; 'FxSound reopened'
        }
        Remove-Item $stateFile
    }
    if ($Radio) { & (Join-Path $PSScriptRoot 'radio-mode.ps1') -Mode Windows }
}

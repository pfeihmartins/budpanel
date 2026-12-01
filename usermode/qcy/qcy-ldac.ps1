<#
.SYNOPSIS
  Reads, and on request sets, LDAC and dual connection ("one drags two") on the QCY MeloBuds
  Pro from Windows, through the headphones' own control channel (RFCOMM, UUID 0x7033).

.DESCRIPTION
  Protocol from the QCY Android app 4.0.7 (WuQi SDK, org.wuqi.android.sdk.protocol.sound.
  SoundProtocol3936), read statically with jadx; nothing of the app runs here.
    frame  = 70 33 | FF (reserved) | length (2 bytes, little endian, whole frame) | command (2)
             | data | checksum (low byte of the sum of all previous bytes)
    reply  = 33 70 FF | length | status | ... | checksum
  Commands used (SoundProtocolDelegates key -> command group):
    ALL_DEVICE_INFORMATION (0)  A1 51          read: battery, firmware, expand block (LDAC, dual)
    READ_THE_LDAC_STATUS   (21) A1 57          read
    SET_THE_LDAC_STATUS    (22) A1 FF + 00|01  write; the app warns this reboots the headphones
    SET_ONE_DRAG_TWO       (28) AB F4 + 00|01  write
  Never sent: reset (A1 52..), clear pairing, factory reset, OTA - nothing else is implemented.

  Without -Ldac / -Multipoint it only reads.
#>
param(
    [string] $Address = $(Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Devices' -ErrorAction SilentlyContinue | Where-Object { $n = (Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue).Name; $n -and [Text.Encoding]::UTF8.GetString($n) -match 'MeloBuds|QCY' } | Select-Object -First 1 | ForEach-Object { ($_.PSChildName -replace '(..)(?!$)', '$1:').ToUpper() }),
    [ValidateSet('On', 'Off')][string] $Ldac,
    [ValidateSet('On', 'Off')][string] $Multipoint,
    [switch] $Raw
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Net;
using System.Net.Sockets;

public class QcyBthEndPoint : EndPoint {
    public const AddressFamily AF_BTH = (AddressFamily)32;
    ulong addr; Guid svc;
    public QcyBthEndPoint(ulong a, Guid s) { addr = a; svc = s; }
    public override AddressFamily AddressFamily { get { return AF_BTH; } }
    public override SocketAddress Serialize() {
        var sa = new SocketAddress(AF_BTH, 30);   // SOCKADDR_BTH: family, btAddr, serviceClassId, port
        byte[] b = BitConverter.GetBytes(addr); for (int i = 0; i < 8; i++) sa[2 + i] = b[i];
        byte[] g = svc.ToByteArray(); for (int i = 0; i < 16; i++) sa[10 + i] = g[i];
        return sa;
    }
    public override EndPoint Create(SocketAddress sa) { return this; }
}

public static class Qcy {
    public static byte[] Frame(byte c1, byte c2, byte[] data) {
        int n = 8 + (data == null ? 0 : data.Length);
        var f = new byte[n];
        f[0] = 0x70; f[1] = 0x33; f[2] = 0xFF; f[3] = (byte)(n & 0xFF); f[4] = (byte)(n >> 8);
        f[5] = c1; f[6] = c2;
        if (data != null) Array.Copy(data, 0, f, 7, data.Length);
        int sum = 0; for (int i = 0; i < n - 1; i++) sum += f[i];
        f[n - 1] = (byte)(sum & 0xFF);
        return f;
    }

    public static Socket Open(ulong addr) {
        var s = new Socket(QcyBthEndPoint.AF_BTH, SocketType.Stream, (ProtocolType)3);
        s.Connect(new QcyBthEndPoint(addr, new Guid("00007033-0000-1000-8000-00805F9B34FB")));
        s.ReceiveTimeout = 300;
        return s;
    }

    // Sends one frame and collects complete reply frames (33 70 FF len...) for up to timeoutMs.
    public static List<byte[]> Ask(Socket s, byte[] frame, int timeoutMs) {
        s.Send(frame);
        var buf = new List<byte>(); var replies = new List<byte[]>();
        var tmp = new byte[2048];
        var end = DateTime.UtcNow.AddMilliseconds(timeoutMs);
        while (DateTime.UtcNow < end) {
            int n = 0;
            try { n = s.Receive(tmp); } catch (SocketException e) { if (e.SocketErrorCode != SocketError.TimedOut) throw; }
            for (int i = 0; i < n; i++) buf.Add(tmp[i]);
            while (buf.Count >= 5) {
                int start = -1;
                for (int i = 0; i + 2 < buf.Count; i++) if (buf[i] == 0x33 && buf[i + 1] == 0x70 && buf[i + 2] == 0xFF) { start = i; break; }
                if (start < 0) { buf.Clear(); break; }
                if (start > 0) buf.RemoveRange(0, start);
                if (buf.Count < 5) break;
                int len = buf[3] | (buf[4] << 8);
                if (len < 8 || len > 1024) { buf.RemoveAt(0); continue; }
                if (buf.Count < len) break;
                replies.Add(buf.GetRange(0, len).ToArray());
                buf.RemoveRange(0, len);
            }
            if (replies.Count > 0 && n == 0) break;
        }
        return replies;
    }
}
'@

function Hex([byte[]] $b) { ($b | ForEach-Object { $_.ToString('x2') }) -join ' ' }
function Show-Frame($label, [byte[]] $f) { if ($Raw) { "  $label $(Hex $f)" } }

function Read-State($s) {
    $state = [ordered]@{}
    # ALL_DEVICE_INFORMATION
    $q = [Qcy]::Frame(0xA1, 0x51, $null); Show-Frame '>' $q
    foreach ($r in [Qcy]::Ask($s, $q, 1500)) {
        Show-Frame '<' $r
        if ($r[5] -eq 0xA1 -and $r[6] -eq 0x51 -and $r.Length -ge 94) {
            $p = $r[8..($r.Length - 2)]
            $state.Battery = '{0}% / {1}%' -f (($p[2] + 1) * 10), (($p[3] + 1) * 10)
            $state.Firmware = '{0} / {1}' -f [Text.Encoding]::ASCII.GetString($p, 6, 5), [Text.Encoding]::ASCII.GetString($p, 11, 5)
            $b = $p[54]
            $x = $p[($b + 60)..($b + 79)]
            $state.LdacFromInfo = $x[3] -eq 1
            $state.DualConnection = $x[4] -eq 1
        }
    }
    # READ_THE_LDAC_STATUS
    $q = [Qcy]::Frame(0xA1, 0x57, $null); Show-Frame '>' $q
    foreach ($r in [Qcy]::Ask($s, $q, 1500)) {
        Show-Frame '<' $r
        if ($r[5] -eq 0xA1 -and $r[6] -eq 0x57 -and $r.Length -ge 11) { $state.Ldac = $r[9] -eq 1 }
    }
    [pscustomobject]$state
}

$addr = [Convert]::ToUInt64(($Address -replace '[^0-9A-Fa-f]', ''), 16)
$s = [Qcy]::Open($addr)
try {
    'Before:'; Read-State $s | Format-List | Out-String | ForEach-Object { $_.TrimEnd() }
    if ($Multipoint) {
        $q = [Qcy]::Frame(0xAB, 0xF4, [byte[]]@([int]($Multipoint -eq 'On')))
        "Setting dual connection $Multipoint"; Show-Frame '>' $q
        foreach ($r in [Qcy]::Ask($s, $q, 2000)) { Show-Frame '<' $r }
    }
    if ($Ldac) {
        $q = [Qcy]::Frame(0xA1, 0xFF, [byte[]]@([int]($Ldac -eq 'On')))
        "Setting LDAC $Ldac (the headphones may restart)"; Show-Frame '>' $q
        foreach ($r in [Qcy]::Ask($s, $q, 2000)) { Show-Frame '<' $r }
    }
} finally { $s.Close() }
if ($Ldac -or $Multipoint) {
    'Waiting for the headphones (10 s)...'; Start-Sleep -Seconds 10
    try { $s = [Qcy]::Open($addr); try { 'After:'; Read-State $s | Format-List | Out-String | ForEach-Object { $_.TrimEnd() } } finally { $s.Close() } }
    catch { "Could not read back yet ($($_.Exception.Message)); run the script again in a moment." }
}

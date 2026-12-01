<#
.SYNOPSIS
  Opens the QCY MeloBuds Pro vendor RFCOMM services (UUID 0x7033, 0x7034, SPP 0x1101) and
  only LISTENS: nothing is written to the headphones. Prints whatever they send on their own.
#>
param([string] $Address = $(Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Devices' -ErrorAction SilentlyContinue | Where-Object { $n = (Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue).Name; $n -and [Text.Encoding]::UTF8.GetString($n) -match 'MeloBuds|QCY' } | Select-Object -First 1 | ForEach-Object { ($_.PSChildName -replace '(..)(?!$)', '$1:').ToUpper() }), [int] $Seconds = 12,
      [string[]] $Services = @('00007033-0000-1000-8000-00805F9B34FB', '00007034-0000-1000-8000-00805F9B34FB', '00001101-0000-1000-8000-00805F9B34FB'))
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Net;
using System.Net.Sockets;

public class BthEndPoint : EndPoint {
    public const AddressFamily AF_BTH = (AddressFamily)32;
    public ulong Address; public Guid Service; public int Port;
    public BthEndPoint(ulong a, Guid s) { Address = a; Service = s; Port = 0; }
    public override AddressFamily AddressFamily { get { return AF_BTH; } }
    public override SocketAddress Serialize() {
        // SOCKADDR_BTH (pack 1): USHORT family; BTH_ADDR btAddr; GUID serviceClassId; ULONG port
        var sa = new SocketAddress(AF_BTH, 30);
        byte[] b = BitConverter.GetBytes(Address);
        for (int i = 0; i < 8; i++) sa[2 + i] = b[i];
        byte[] g = Service.ToByteArray();
        for (int i = 0; i < 16; i++) sa[10 + i] = g[i];
        byte[] p = BitConverter.GetBytes(Port);
        for (int i = 0; i < 4; i++) sa[26 + i] = p[i];
        return sa;
    }
    public override EndPoint Create(SocketAddress sa) { return this; }
}

public static class QcyListen {
    public static Socket Connect(ulong addr, Guid service) {
        var s = new Socket(BthEndPoint.AF_BTH, SocketType.Stream, (ProtocolType)3 /* BTHPROTO_RFCOMM */);
        s.Connect(new BthEndPoint(addr, service));
        s.ReceiveTimeout = 500;
        return s;
    }
}
'@

$addr = [Convert]::ToUInt64(($Address -replace '[^0-9A-Fa-f]', ''), 16)
foreach ($svc in $Services) {
    "=== service $svc (listen only, $Seconds s)"
    $s = $null
    try {
        $s = [QcyListen]::Connect($addr, [Guid]$svc)
        'connected'
        $buf = New-Object byte[] 4096; $total = 0
        $end = (Get-Date).AddSeconds($Seconds)
        while ((Get-Date) -lt $end) {
            try {
                $n = $s.Receive($buf)
                if ($n -eq 0) { 'closed by the headphones'; break }
                $total += $n
                '{0:HH:mm:ss.fff} +{1}: {2}' -f (Get-Date), $n, (($buf[0..([Math]::Min($n, 96) - 1)] | ForEach-Object { $_.ToString('x2') }) -join ' ')
            } catch [System.Net.Sockets.SocketException] { if ($_.Exception.SocketErrorCode -ne 'TimedOut') { "socket: $($_.Exception.SocketErrorCode)"; break } }
        }
        "received $total bytes"
    } catch { "error: $($_.Exception.Message)" } finally { if ($s) { $s.Close() } }
}

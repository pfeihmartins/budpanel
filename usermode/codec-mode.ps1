<#
.SYNOPSIS
  Puts the MeloBuds on one codec: Windows AAC, Windows SBC or LDAC (our stack).

.DESCRIPTION
  Runs as LocalSystem from the scheduled tasks "\QCY MeloBuds\Codec AAC|SBC|LDAC" (installed
  once by install-tray-tasks.ps1, startable by the signed-in user without a UAC prompt), or
  by hand as administrator. The tray app does the user-side part (FxSound app, default device).

  Ldac      : radio to WinUSB live (Intel offload off: offload-mode.ps1), then ldacsvc-bt runs
              in this process until another codec is chosen: loopback of the FxSound endpoint ->
              LDAC. LocalSystem lets it reuse the Windows pairing of the headphones.
  Aac / Sbc : stops ldacsvc-bt, radio back to the Intel driver, BthA2dp's AAC switch
              (BluetoothAacEnable) for the codec; the A2DP devnode restarts only if it changed.
#>
param([Parameter(Mandatory)][ValidateSet('Aac', 'Sbc', 'Ldac')][string] $Codec,
      [string] $Address = $(Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Devices' -ErrorAction SilentlyContinue | Where-Object { $n = (Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue).Name; $n -and [Text.Encoding]::UTF8.GetString($n) -match 'MeloBuds|QCY' } | Select-Object -First 1 | ForEach-Object { ($_.PSChildName -replace '(..)(?!$)', '$1:').ToUpper() }), [string] $Endpoint = 'FxSound')
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$build = Join-Path (Split-Path $here) 'build'
$hex = ($Address -replace '[^0-9A-Fa-f]', '').ToUpper()
$stateDir = Join-Path $env:ProgramData 'LdacA2dp'
New-Item -ItemType Directory -Force $stateDir | Out-Null
$logFile = Join-Path $stateDir 'codec-mode.log'
function Log($m) { $line = '{0:HH:mm:ss.fff} [{1}] {2}' -f (Get-Date), $Codec, $m; $line; Add-Content $logFile $line }

function Get-RadioService {
    $r = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_8087&PID_0026\*'
    (Get-PnpDeviceProperty -InstanceId $r.InstanceId -KeyName DEVPKEY_Device_Service).Data
}

if ($Codec -eq 'Ldac') {
    Log 'start'
    if ((Get-RadioService) -ne 'WINUSB') { & "$here\radio-mode.ps1" -Mode Ldac | ForEach-Object { Log $_ } }
    Log 'radio on WinUSB'
    if (Get-Process ldacsvc-bt -ErrorAction SilentlyContinue) { Log 'ldacsvc-bt already runs'; return }
    $exe = Join-Path $build 'cmake\ldacsvc-bt.exe'
    $log = Join-Path $build ("session-{0}.log" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
    Log "ldacsvc-bt -> $log"
    # runs until codec-mode -Codec Aac|Sbc stops it
    & $exe --sink btstack --address $Address --source "loopback:$Endpoint" --firmware (Join-Path $build 'firmware') *> $log
    Log "ldacsvc-bt ended ($LASTEXITCODE)"
    return
}

Log 'start'
$svc = Get-Process ldacsvc-bt -ErrorAction SilentlyContinue
if ($svc) { $svc | Stop-Process -Force; Log 'ldacsvc-bt stopped' }
Get-ScheduledTask -TaskPath '\QCY MeloBuds\' -TaskName 'Codec LDAC' -ErrorAction SilentlyContinue | Stop-ScheduledTask -ErrorAction SilentlyContinue
if ((Get-RadioService) -eq 'WINUSB') { & "$here\radio-mode.ps1" -Mode Windows | ForEach-Object { Log $_ } }

$key = 'HKLM:\SYSTEM\CurrentControlSet\Services\BthA2dp\Parameters'
New-Item -Path $key -Force | Out-Null
$want = [int]($Codec -eq 'Aac')
$now = (Get-ItemProperty $key -Name BluetoothAacEnable -ErrorAction SilentlyContinue).BluetoothAacEnable
if ($null -eq $now) { $now = 1 }   # absent: AAC allowed (Windows default)
if ($now -ne $want) {
    Set-ItemProperty $key -Name BluetoothAacEnable -Value $want -Type DWord
    Log "BluetoothAacEnable = $want"
    # reconnect the A2DP stream so the codec is negotiated again
    $a2dp = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match '^BTHENUM\\\{0000110B' -and $_.InstanceId -match $hex }
    if ($a2dp) {
        Stop-Service AudioEndpointBuilder -Force
        try { pnputil /restart-device "$($a2dp.InstanceId)" | Out-Null } finally { Start-Service Audiosrv }
        Log 'A2DP restarted'
    }
}
Log "done: Windows $Codec"

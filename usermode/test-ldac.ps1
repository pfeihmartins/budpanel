<#
.SYNOPSIS
  One supervised LDAC test over the user-mode route: radio -> LDAC mode, ldacsvc-bt runs once
  as LocalSystem (so it can reuse the Windows pairing of the headphones), radio -> Windows.
  Run as administrator. The radio always goes back to Windows, whatever happens.

.DESCRIPTION
  LocalSystem is needed only to read the headphones' link key that Windows keeps under
  HKLM\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Keys. The test runs through a
  temporary scheduled task that is deleted at the end; the key never leaves this machine
  (BTstack stores it in %ProgramData%\LdacA2dp\btstack).
#>
param(
    [string] $Address = $(Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Devices' -ErrorAction SilentlyContinue | Where-Object { $n = (Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue).Name; $n -and [Text.Encoding]::UTF8.GetString($n) -match 'MeloBuds|QCY' } | Select-Object -First 1 | ForEach-Object { ($_.PSChildName -replace '(..)(?!$)', '$1:').ToUpper() }),
    [string] $Source,                 # default: build\tone-96k.wav
    [int] $Seconds = 12,
    [string] $Exe,                    # default: build\cmake\ldacsvc-bt.exe
    [string] $Firmware,               # default: build\firmware
    [switch] $StayInLdac              # keep the radio in LDAC mode afterwards (repeat tests without a restart)
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot
$build = Join-Path $repo 'build'
if (-not $Exe) { $Exe = Join-Path $build 'cmake\ldacsvc-bt.exe' }
if (-not $Firmware) { $Firmware = Join-Path $build 'firmware' }
if (-not $Source) { $Source = 'wav:' + (Join-Path $build 'tone-96k.wav') }
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$log = Join-Path $build "bt-test-$stamp.log"
$pklg = Join-Path $build "bt-test-$stamp.pklg"
$wrapper = Join-Path $build 'bt-test-run.cmd'
$task = 'melobuds-ldac-test'

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }
foreach ($p in $Exe, $Firmware) { if (-not (Test-Path $p)) { throw "Missing: $p" } }

"@echo off`r`n`"$Exe`" --sink btstack --address $Address --source `"$Source`" --seconds $Seconds --firmware `"$Firmware`" --hci-dump `"$pklg`" > `"$log`" 2>&1" |
    Set-Content $wrapper -Encoding ASCII

# After radio-mode.ps1 -Mode Ldac -AtNextBoot and a restart the radio is already on WinUSB.
$radio = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_8087&PID_0026\*'
$flags = [int64](Get-PnpDeviceProperty -InstanceId $radio.InstanceId -KeyName DEVPKEY_Device_DevNodeStatus).Data
$onWinUsb = (Get-PnpDeviceProperty -InstanceId $radio.InstanceId -KeyName DEVPKEY_Device_Service).Data -eq 'WINUSB' -and -not ($flags -band 0x00000100)   # DN_NEED_RESTART
if (-not $onWinUsb) { & (Join-Path $PSScriptRoot 'radio-mode.ps1') -Mode Ldac }
try {
    schtasks /create /tn $task /tr "cmd /c `"$wrapper`"" /sc once /st 23:59 /ru SYSTEM /rl HIGHEST /f | Out-Host
    schtasks /run /tn $task | Out-Host
    Write-Host '>>> Radio in LDAC mode: take the headphones out of the case now.' -ForegroundColor Yellow
    $deadline = (Get-Date).AddSeconds($Seconds + 110)   # boot + up to 60 s of connection attempts + the test
    Start-Sleep -Seconds 2
    while ((Get-ScheduledTask -TaskName $task).State -eq 'Running' -and (Get-Date) -lt $deadline) { Start-Sleep -Seconds 1 }
    if ((Get-ScheduledTask -TaskName $task).State -eq 'Running') {
        Write-Warning 'Test still running at the deadline: stopping it.'
        Stop-ScheduledTask -TaskName $task
        Get-Process ldacsvc-bt -ErrorAction SilentlyContinue | Stop-Process -Force
    }
} finally {
    schtasks /delete /tn $task /f 2>$null | Out-Null
    Get-Process ldacsvc-bt -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 1
    if ($StayInLdac) {
        Write-Host 'Radio stays in LDAC mode (Windows Bluetooth off). Back: radio-mode.ps1 -Mode Windows' -ForegroundColor Yellow
    } else {
        & (Join-Path $PSScriptRoot 'radio-mode.ps1') -Mode Windows
    }
}
"log: $log"
"hci: $pklg"
if (Test-Path $log) { Get-Content $log }

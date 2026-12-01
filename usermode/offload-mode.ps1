<#
.SYNOPSIS
  Turns the Intel Smart Sound Bluetooth audio offload off (or back on). Run as administrator.

.DESCRIPTION
  melobuds fork. The offload device (INTELAUDIO\...LINKTYPE_03, "Intel Smart Sound Technology
  for Bluetooth Audio") holds the headphones' A2DP devnode open in the kernel, which vetoes
  handing the radio to WinUSB while Windows runs. Without it Windows plays Bluetooth audio
  through Microsoft's host path (BthA2dp), still SBC/AAC, and the radio can be switched live.
  Disabling takes effect after a restart; -On puts it back (also after a restart).
#>
param([ValidateSet('Off', 'On', 'Status')][string] $Mode = 'Status')
$ErrorActionPreference = 'Stop'
$dev = @(Get-PnpDevice | Where-Object { $_.InstanceId -like 'INTELAUDIO\*LINKTYPE_03*' })
if ($dev.Count -eq 0) { throw 'Intel Smart Sound Bluetooth audio device not found.' }
foreach ($d in $dev) {
    if ($Mode -eq 'Off') { Disable-PnpDevice -InstanceId $d.InstanceId -Confirm:$false }
    elseif ($Mode -eq 'On') { Enable-PnpDevice -InstanceId $d.InstanceId -Confirm:$false }
    $p = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_ProblemCode).Data
    $f = [int64](Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DevNodeStatus).Data
    '{0}: status {1}, problem {2}{3}' -f $d.FriendlyName, (Get-PnpDevice -InstanceId $d.InstanceId).Status, $p, $(if ($f -band 0x100) { ', restart pending' } else { '' })
}

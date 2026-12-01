<#
.SYNOPSIS
  Undoes sign-winusb-inf.ps1: puts the radio back on the Intel driver if needed, removes the
  IntelBtWinUsb package from the driver store and the local certificate from Root and
  TrustedPublisher. Run as administrator.
#>
$ErrorActionPreference = 'Continue'
$subject = 'CN=melobuds-ldac WinUSB (local, key destroyed)'
& (Join-Path (Split-Path $PSScriptRoot) 'radio-mode.ps1') -Mode Windows
$list = pnputil /enum-drivers | Out-String
foreach ($block in ($list -split "(\r?\n){2,}")) {
    if ($block -match '(?i)intelbtwinusb\.inf' -and $block -match '(oem\d+\.inf)') {
        Write-Host "removing $($Matches[1])"
        pnputil /delete-driver $Matches[1] /force | Out-Host
    }
}
foreach ($store in 'Root', 'TrustedPublisher') {
    Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object { $_.Subject -eq $subject } | Remove-Item
}
Write-Host 'Done.'

<#
.SYNOPSIS
  Builds and signs the catalog of IntelBtWinUsb.inf with a one-use key, trusts its public
  certificate on this machine and stages the package in the driver store. Run as administrator.

.DESCRIPTION
  Windows installs a driver package only if its catalog is signed by a trusted publisher.
  This package carries no binary (it reuses Microsoft's winusb.sys), so a local certificate
  is enough and Secure Boot stays on. To keep that trust from being usable for anything
  else, the private key is created non-exportable in the current user's store, used once,
  and deleted: afterwards no one can sign anything with it.

  Changes: LocalMachine\Root and LocalMachine\TrustedPublisher get the public certificate
  "CN=melobuds-ldac WinUSB (local, key destroyed)"; pnputil adds the package to the driver
  store (it is NOT installed on any device: radio-mode.ps1 does that on request).
  Undo: unsign-winusb-inf.ps1 (removes the package and the certificate).
#>
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$subject = 'CN=melobuds-ldac WinUSB (local, key destroyed)'
$repo = Split-Path (Split-Path $here)
$pk = Join-Path $repo 'driver\packages'
# inf2cat comes with the WDK package, signtool with Microsoft.Windows.SDK.CPP (not .x64)
$inf2cat = Get-ChildItem $pk -Recurse -Filter inf2cat.exe -ErrorAction SilentlyContinue | Sort-Object FullName | Select-Object -Last 1
$signtool = Get-ChildItem $pk -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue | Where-Object FullName -match '\\x64\\signtool\.exe$' | Sort-Object FullName | Select-Object -Last 1
if (-not $inf2cat -or -not $signtool) { throw 'inf2cat/signtool not found: restore driver\packages.vs17.config first.' }

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }

Write-Host '==> catalog'
Remove-Item (Join-Path $here 'IntelBtWinUsb.cat') -ErrorAction SilentlyContinue
& $inf2cat.FullName /driver:$here /os:10_X64 /uselocaltime | Out-Host
if ($LASTEXITCODE -ne 0) { throw "inf2cat failed ($LASTEXITCODE)" }

Write-Host '==> one-use signing key'
$cert = New-SelfSignedCertificate -Subject $subject -Type CodeSigningCert -KeyExportPolicy NonExportable `
    -KeyUsage DigitalSignature -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 `
    -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(10)
try {
    & $signtool.FullName sign /fd SHA256 /sha1 $cert.Thumbprint /s My (Join-Path $here 'IntelBtWinUsb.cat') | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "signtool failed ($LASTEXITCODE)" }
    $cer = Join-Path $here 'IntelBtWinUsb.cer'
    Export-Certificate -Cert $cert -FilePath $cer | Out-Null
} finally {
    # the private key goes away whatever happened above
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey -ErrorAction SilentlyContinue
}
if (Test-Path "Cert:\CurrentUser\My\$($cert.Thumbprint)") { throw 'The signing key could not be deleted: stop and check Cert:\CurrentUser\My.' }
Write-Host "   key deleted; only the public certificate remains ($cer)"

Write-Host '==> trusting the public certificate (Root + TrustedPublisher)'
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null

Write-Host '==> staging the package (not installed on any device)'
pnputil /add-driver (Join-Path $here 'IntelBtWinUsb.inf') | Out-Host
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 259) { throw "pnputil failed ($LASTEXITCODE)" }
Write-Host 'Done. radio-mode.ps1 -Mode Ldac uses it.'

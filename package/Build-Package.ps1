<#
.SYNOPSIS
  Monta o pacote de instalação a partir do que está compilado em build\: uma pasta
  dist\QCY-MeloBuds-<data> e o .zip dela, prontos para levar a outra máquina.

.DESCRIPTION
  Compile antes (build\tools\tray.cmd, qcycodec.cmd e cmake-all.cmd). Leva:
    qcytray.exe, qcycodec.exe, ldacsvc-bt.exe   (sem dependência de runtime do Visual C++)
    firmware\   firmwares Intel (ibt-*) + licença
    driver\     IntelBtWinUsb.inf/.cat/.cer (pacote WinUSB já assinado; chave apagada)
    Instalar.cmd, Install.ps1, Desinstalar.cmd, Uninstall.ps1, LEIA-ME.txt
#>
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot
$build = Join-Path $repo 'build'
$version = (Get-Content (Join-Path $repo 'VERSION') -Raw).Trim()
$name = "budpanel-$version"
$out = Join-Path $repo "dist\$name"

$need = @{
    'qcytray.exe'    = "$build\tray\qcytray.exe"
    'qcycodec.exe'   = "$build\tray\qcycodec.exe"
    'ldacsvc-bt.exe' = "$build\cmake\ldacsvc-bt.exe"
}
foreach ($k in $need.Keys) { if (-not (Test-Path $need[$k])) { throw "Falta $($need[$k]): compile antes." } }
foreach ($f in 'IntelBtWinUsb.inf', 'intelbtwinusb.cat', 'IntelBtWinUsb.cer') {
    if (-not (Test-Path "$repo\usermode\winusb-intel\$f")) { throw "Falta usermode\winusb-intel\$f (rode sign-winusb-inf.ps1)." }
}

if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Force "$out\firmware", "$out\driver" | Out-Null
foreach ($k in $need.Keys) { Copy-Item $need[$k] "$out\$k" }
Copy-Item "$build\firmware\ibt-*", "$build\firmware\LICENCE*" "$out\firmware"
Copy-Item "$repo\usermode\winusb-intel\IntelBtWinUsb.inf", "$repo\usermode\winusb-intel\intelbtwinusb.cat",
          "$repo\usermode\winusb-intel\IntelBtWinUsb.cer" "$out\driver"
foreach ($f in 'Instalar.cmd', 'Install.ps1', 'Desinstalar.cmd', 'Uninstall.ps1', 'LEIA-ME.txt', 'TERCEIROS.txt') {
    Copy-Item "$PSScriptRoot\$f" "$out\$f"
}
Copy-Item "$repo\LICENSE", "$repo\NOTICE", "$repo\VERSION" $out

$zip = "$out.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path "$out\*" -DestinationPath $zip
$size = (Get-Item $zip).Length / 1MB
"Pacote: $out"
"Zip:    $zip ({0:N1} MB)" -f $size

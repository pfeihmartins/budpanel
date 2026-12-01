<#
.SYNOPSIS
  Desinstala o QCY MeloBuds: volta o rádio para o driver Intel, religa o offload de áudio da
  Intel (se o instalador o desligou), remove o pacote WinUSB, o certificado, as tarefas, a
  inicialização com o Windows e os arquivos. Rode pelo Desinstalar.cmd.
#>
$ErrorActionPreference = 'Continue'
$p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Rode pelo Desinstalar.cmd (precisa de administrador).' }

$dst = Join-Path $env:ProgramFiles 'QCY MeloBuds'
$data = Join-Path $env:ProgramData 'LdacA2dp'
$state = Join-Path $data 'install-state.json'
$st = if (Test-Path $state) { Get-Content $state -Raw | ConvertFrom-Json } else { $null }
function Step($m) { Write-Host "`n==> $m" -ForegroundColor Cyan }

Step 'Fechando o painel e voltando ao AAC'
Get-Process qcytray -ErrorAction SilentlyContinue | Stop-Process -Force
$radio = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_8087&PID_0026\*' | Select-Object -First 1
if ($radio -and (Get-PnpDeviceProperty -InstanceId $radio.InstanceId -KeyName DEVPKEY_Device_Service).Data -eq 'WINUSB') {
    & (Join-Path $dst 'qcycodec.exe') aac | Out-Null   # radio back to the Intel driver, LDAC service stopped
}
Get-Process ldacsvc-bt, qcycodec -ErrorAction SilentlyContinue | Stop-Process -Force

Step 'Tarefas'
$svc = New-Object -ComObject Schedule.Service
$svc.Connect()
try {
    $folder = $svc.GetFolder('\QCY MeloBuds')
    foreach ($t in @($folder.GetTasks(1))) { $folder.DeleteTask($t.Name, 0) }
    $svc.GetFolder('\').DeleteFolder('QCY MeloBuds', 0)
} catch { }

Step 'Pacote WinUSB e certificado'
$oem = pnputil /enum-drivers | Out-String
foreach ($block in ($oem -split "`r?`n`r?`n")) {
    if ($block -match 'melobuds-ldac' -and $block -match '(oem\d+\.inf)') { pnputil /delete-driver $Matches[1] /force | Out-Null }
}
if ($st -and $st.CertThumbprint) {
    foreach ($store in 'Root', 'TrustedPublisher') { Remove-Item "Cert:\LocalMachine\$store\$($st.CertThumbprint)" -ErrorAction SilentlyContinue }
}

if ($st) {
    Step 'Offload de áudio Bluetooth da Intel'
    foreach ($id in @($st.OffloadDisabledByUs)) { if ($id) { Enable-PnpDevice -InstanceId $id -Confirm:$false } }
}

Step 'Inicialização com o Windows e arquivos'
Remove-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'QCY MeloBuds' -ErrorAction SilentlyContinue
# the LDAC output keeps the headphones' name if a session ended without AAC: qcycodec aac above restores it
Remove-Item $data -Recurse -Force -ErrorAction SilentlyContinue
$entry = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\QCYDesktop'
$location = (Get-ItemProperty $entry -ErrorAction SilentlyContinue).InstallLocation
if ($location -and $location -ne $dst) {
    Remove-Item -LiteralPath (Join-Path $location 'qcytray.exe') -Force -ErrorAction SilentlyContinue
    if ((Test-Path -LiteralPath $location) -and !(Get-ChildItem -LiteralPath $location -Force)) {
        [IO.Directory]::Delete($location)
    }
}
$shell = New-Object -ComObject WScript.Shell
foreach ($folderName in 'CommonPrograms','CommonDesktopDirectory') {
    $link = Join-Path ([Environment]::GetFolderPath($folderName)) 'BudPanel.lnk'
    if ($location -and (Test-Path -LiteralPath $link) -and $shell.CreateShortcut($link).TargetPath -eq (Join-Path $location 'qcytray.exe')) {
        Remove-Item -LiteralPath $link -Force
    }
}
Remove-Item -LiteralPath $entry -ErrorAction SilentlyContinue
foreach ($name in 'qcytray.exe','qcycodec.exe','ldacsvc-bt.exe','Desinstalar.cmd','Uninstall.ps1','LEIA-ME.txt','TERCEIROS.txt','LICENSE','NOTICE','VERSION') {
    Remove-Item -LiteralPath (Join-Path $dst $name) -Force -ErrorAction SilentlyContinue
}
foreach ($folder in 'driver','firmware') {
    $path = Join-Path $dst $folder
    $mask = if ($folder -eq 'driver') { '^(IntelBtWinUsb\.(inf|cat|cer))$' } else { '^(ibt-[\w-]+\.(sfi|ddc)|LICENCE\.ibt_firmware)$' }
    Get-ChildItem -LiteralPath $path -File -ErrorAction SilentlyContinue | Where-Object Name -match $mask | Remove-Item -Force
    if ((Test-Path -LiteralPath $path) -and !(Get-ChildItem -LiteralPath $path -Force)) { [IO.Directory]::Delete($path) }
}
if ((Test-Path -LiteralPath $dst) -and !(Get-ChildItem -LiteralPath $dst -Force)) { [IO.Directory]::Delete($dst) }
Write-Host "Desinstalado." -ForegroundColor Green

<#
.SYNOPSIS
  Instala o QCY MeloBuds (painel na bandeja + LDAC sem desligar o Secure Boot) nesta máquina.
  Rode pelo Instalar.cmd (pede administrador uma vez).

.DESCRIPTION
  O que faz, em ordem:
    1. confere a máquina: Windows 11 x64, rádio Bluetooth Intel compatível, saída FxSound,
       fones já pareados no Windows (avisa o que faltar; o painel funciona mesmo sem LDAC);
    2. copia os programas para "%ProgramFiles%\QCY MeloBuds";
    3. confia no certificado público do pacote WinUSB (Raiz + Editores Confiáveis) e registra
       o pacote no Windows (pnputil). O driver é o WinUSB da própria Microsoft;
    4. guarda qual é o driver Intel desta máquina (para voltar ao AAC);
    5. desliga o offload de áudio Bluetooth da Intel, se existir (senão o Windows recusa a troca
       do rádio com o áudio aberto); o desinstalador religa;
    6. cria %ProgramData%\LdacA2dp com escrita para os usuários (ajustes e pedidos do painel);
    7. registra as tarefas "\QCY MeloBuds\Codec AAC|SBC|LDAC" (trocam o codec sem UAC);
    8. coloca o painel para iniciar com o Windows e o abre.
  Tudo é desfeito pelo Desinstalar.cmd.
#>
param([switch] $NoStart, [string] $PanelDirectory = (Join-Path $env:ProgramFiles 'QCY MeloBuds'))
$ErrorActionPreference = 'Stop'
$p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Rode pelo Instalar.cmd (precisa de administrador).' }

$src = $PSScriptRoot
$dst = Join-Path $env:ProgramFiles 'QCY MeloBuds'
$data = Join-Path $env:ProgramData 'LdacA2dp'
$state = Join-Path $data 'install-state.json'
function Step($m) { Write-Host "`n==> $m" -ForegroundColor Cyan }
function Warn($m) { Write-Host "    ! $m" -ForegroundColor Yellow }
function Ok($m) { Write-Host "    $m" -ForegroundColor Green }

# ---------------------------------------------------------------- 1. checks
Step 'Conferindo a máquina'
$os = Get-CimInstance Win32_OperatingSystem
if ([int]$os.BuildNumber -lt 22000 -or -not [Environment]::Is64BitOperatingSystem) { throw 'Precisa de Windows 11 64 bits.' }
Ok "Windows $($os.Caption) build $($os.BuildNumber)"

$radio = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_8087&PID_0026\*' | Select-Object -First 1
$ldacOk = [bool]$radio
if ($radio) { Ok "Rádio Bluetooth Intel AX201 encontrado" }
else {
    $other = Get-PnpDevice -PresentOnly -Class Bluetooth | Where-Object InstanceId -like 'USB\*' | Select-Object -First 1
    Warn "Rádio Bluetooth Intel AX201 (USB\VID_8087&PID_0026) não encontrado$(if ($other) { ": este PC tem $($other.FriendlyName)" })."
    Warn 'O LDAC não vai funcionar aqui. O painel, a bateria, os ajustes dos fones e AAC/SBC funcionam normalmente.'
}

$fx = Get-ChildItem 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Render' -ErrorAction SilentlyContinue | Where-Object {
    $pp = Get-ItemProperty "$($_.PSPath)\Properties" -ErrorAction SilentlyContinue
    (Get-ItemProperty $_.PSPath).DeviceState -eq 1 -and ($pp.'{b3f8fa53-0004-438e-9003-51a46e139bfc},6' -match 'FxSound')
}
if ($fx) { Ok 'Saída de som do FxSound encontrada (o LDAC toca por ela)' }
else { Warn 'Saída de som do FxSound não encontrada. Instale o FxSound (gratuito, fxsound.com) para o LDAC; o resto funciona sem ele.' }

# the earbuds: any paired device named like QCY / MeloBuds (the app finds them the same way)
$paired = Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Devices' -ErrorAction SilentlyContinue | Where-Object {
    $n = (Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue).Name
    $n -and [Text.Encoding]::UTF8.GetString($n) -match 'MeloBuds|QCY|Bass EP10|Baseus'
} | Select-Object -First 1
if ($paired) { Ok ("Fones pareados no Windows: " + [Text.Encoding]::UTF8.GetString((Get-ItemProperty $paired.PSPath).Name).TrimEnd([char]0)) }
else { Warn 'Nenhum fone compatível pareado neste PC: pareie em Configurações > Bluetooth (o app encontra os fones sozinho depois).' }

# ---------------------------------------------------------------- 2. files
Step "Copiando para $dst"
Get-Process qcytray -ErrorAction SilentlyContinue | Stop-Process -Force
New-Item -ItemType Directory -Force $dst | Out-Null
foreach ($f in 'qcytray.exe', 'qcycodec.exe', 'ldacsvc-bt.exe', 'Uninstall.ps1', 'Desinstalar.cmd', 'LEIA-ME.txt', 'TERCEIROS.txt', 'LICENSE', 'NOTICE', 'VERSION') {
    Copy-Item (Join-Path $src $f) $dst -Force
}
foreach ($d in 'firmware', 'driver') {
    New-Item -ItemType Directory -Force (Join-Path $dst $d) | Out-Null
    Copy-Item (Join-Path $src "$d\*") (Join-Path $dst $d) -Force
}
if ($PanelDirectory -ne $dst) {
    New-Item -ItemType Directory -Force -Path $PanelDirectory | Out-Null
    Copy-Item -LiteralPath (Join-Path $src 'qcytray.exe') -Destination (Join-Path $PanelDirectory 'qcytray.exe') -Force
}
Ok 'Arquivos copiados'

$st = @{ OffloadDisabledByUs = @(); CertThumbprint = ''; RunValue = $false }

if (Test-Path -LiteralPath $state) {
    $previous = Get-Content -LiteralPath $state -Raw | ConvertFrom-Json
    $st.OffloadDisabledByUs = @($previous.OffloadDisabledByUs | Where-Object { $_ })
    $st.CertThumbprint = $previous.CertThumbprint
}
if ($ldacOk) {
    # ------------------------------------------------------------ 3. WinUSB package
    Step 'Registrando o pacote WinUSB do rádio (modo LDAC)'
    $cer = Join-Path $dst 'driver\IntelBtWinUsb.cer'
    $c = New-Object Security.Cryptography.X509Certificates.X509Certificate2 $cer
    foreach ($store in 'Root', 'TrustedPublisher') {
        if (-not (Test-Path "Cert:\LocalMachine\$store\$($c.Thumbprint)")) {
            Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        }
    }
    $st.CertThumbprint = $c.Thumbprint
    $out = pnputil /add-driver (Join-Path $dst 'driver\IntelBtWinUsb.inf') 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0 -and $out -notmatch 'já|already') { Warn "pnputil: $out" } else { Ok 'Pacote registrado (o rádio continua no driver da Intel até você escolher LDAC)' }

    # ------------------------------------------------------------ 4. this machine's Intel driver
    Step 'Guardando o driver Intel desta máquina'
    New-Item -ItemType Directory -Force $data | Out-Null
    $svc = (Get-PnpDeviceProperty -InstanceId $radio.InstanceId -KeyName DEVPKEY_Device_Service).Data
    if ($svc -ne 'WINUSB') {
        $drv = Get-CimInstance Win32_PnPSignedDriver | Where-Object DeviceID -eq $radio.InstanceId | Select-Object -First 1
        [ordered]@{
            InstanceId  = $radio.InstanceId
            Provider    = $drv.DriverProviderName
            Version     = $drv.DriverVersion
            Inf         = $drv.InfName
            Description = $drv.Description
        } | ConvertTo-Json | Set-Content (Join-Path $data 'radio-previous.json') -Encoding UTF8
        Ok "$($drv.DriverProviderName) $($drv.DriverVersion) ($($drv.InfName))"
    } else {
        Warn 'O rádio já está no modo LDAC: mantendo o registro anterior do driver Intel.'
    }

    # ------------------------------------------------------------ 5. Intel audio offload
    Step 'Offload de áudio Bluetooth da Intel'
    $off = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'INTELAUDIO\*LINKTYPE_03*' -and $_.Status -eq 'OK' }
    foreach ($o in $off) {
        Disable-PnpDevice -InstanceId $o.InstanceId -Confirm:$false
        $st.OffloadDisabledByUs += $o.InstanceId
        Ok "Desligado: $($o.FriendlyName) (o Windows passa a usar o caminho comum de áudio Bluetooth)"
    }
    if (-not $off) { Ok 'Nada a fazer' }
}

# ---------------------------------------------------------------- 6. data folder
Step "Pasta de dados $data"
New-Item -ItemType Directory -Force $data | Out-Null
New-Item -ItemType Directory -Force (Join-Path $data 'logs') | Out-Null
$acl = Get-Acl $data
$users = New-Object Security.Principal.SecurityIdentifier 'S-1-5-32-545'
$rule = New-Object Security.AccessControl.FileSystemAccessRule($users, 'Modify', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
$acl.AddAccessRule($rule)
Set-Acl $data $acl
Ok 'Usuários podem gravar ajustes e pedidos do painel'

# ---------------------------------------------------------------- 7. tasks
Step 'Tarefas de troca de codec (sem UAC)'
$svcCom = New-Object -ComObject Schedule.Service
$svcCom.Connect()
$root = $svcCom.GetFolder('\')
try { $folder = $svcCom.GetFolder('\QCY MeloBuds') } catch { $folder = $root.CreateFolder('QCY MeloBuds') }
$sddl = 'D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;AU)'   # SYSTEM/Admins: full; signed-in users: run
foreach ($c in 'AAC', 'SBC', 'LDAC') {
    $def = $svcCom.NewTask(0)
    $def.RegistrationInfo.Description = "QCY MeloBuds: codec $c"
    $def.Principal.UserId = 'S-1-5-18'
    $def.Principal.LogonType = 5
    $def.Principal.RunLevel = 1
    $s = $def.Settings
    $s.DisallowStartIfOnBatteries = $false
    $s.StopIfGoingOnBatteries = $false
    $s.ExecutionTimeLimit = 'PT0S'
    $s.MultipleInstances = 2
    $s.Hidden = $true
    $s.AllowHardTerminate = $true
    $a = $def.Actions.Create(0)
    $a.Path = Join-Path $dst 'qcycodec.exe'
    $a.Arguments = $c.ToLower()
    [void]$folder.RegisterTaskDefinition("Codec $c", $def, 6, 'S-1-5-18', $null, 5, $sddl)
}
Ok 'Tarefas registradas'

# ---------------------------------------------------------------- 8. startup + start
Step 'Painel na bandeja'
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
Set-ItemProperty $run -Name 'QCY MeloBuds' -Value ('"' + (Join-Path $PanelDirectory 'qcytray.exe') + '"')
$st.RunValue = $true
$entry = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\QCYDesktop'
New-Item $entry -Force | Out-Null
$properties = @{
    DisplayName = 'BudPanel'
    DisplayVersion = (Get-Content (Join-Path $src 'VERSION') -Raw).Trim()
    DisplayIcon = (Join-Path $PanelDirectory 'qcytray.exe')
    InstallLocation = $PanelDirectory
    UninstallString = ('"{0}\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "{1}\Uninstall.ps1"' -f $PSHOME, $dst)
}
foreach ($key in $properties.Keys) { Set-ItemProperty $entry -Name $key -Value $properties[$key] }
$st | ConvertTo-Json | Set-Content $state -Encoding UTF8
if (-not $NoStart) {
    # through Explorer, so the tray runs as the signed-in user and not elevated
    Start-Process explorer.exe -ArgumentList ('"' + (Join-Path $PanelDirectory 'qcytray.exe') + '"')
}
$shell = New-Object -ComObject WScript.Shell
foreach ($item in @(
    @{ Choice = $env:QCY_MENU_SHORTCUT; Folder = 'CommonPrograms' },
    @{ Choice = $env:QCY_DESKTOP_SHORTCUT; Folder = 'CommonDesktopDirectory' }
)) {
    if ($null -eq $item.Choice) { continue }
    $link = Join-Path ([Environment]::GetFolderPath($item.Folder)) 'BudPanel.lnk'
    $legacyLink = Join-Path ([Environment]::GetFolderPath($item.Folder)) 'QCY Desktop.lnk'
    if ((Test-Path -LiteralPath $legacyLink) -and
        $shell.CreateShortcut($legacyLink).TargetPath -eq (Join-Path $PanelDirectory 'qcytray.exe')) {
        Remove-Item -LiteralPath $legacyLink -Force
    }
    if ($item.Choice -eq '1') {
        $shortcut = $shell.CreateShortcut($link)
        $shortcut.TargetPath = Join-Path $PanelDirectory 'qcytray.exe'
        $shortcut.WorkingDirectory = $PanelDirectory
        $shortcut.Save()
    } elseif (Test-Path -LiteralPath $link) {
        if ([IO.Path]::GetFileName($shell.CreateShortcut($link).TargetPath) -eq 'qcytray.exe') {
            Remove-Item -LiteralPath $link -Force
        }
    }
}
Ok 'Inicia com o Windows; ícone na bandeja (seta ^)'

Write-Host "`nPronto." -ForegroundColor Green
if (-not $ldacOk) { Write-Host 'LDAC indisponível nesta máquina (rádio diferente); o restante está instalado.' -ForegroundColor Yellow }

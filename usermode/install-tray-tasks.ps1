<#
.SYNOPSIS
  Installs (or with -Remove, removes) the scheduled tasks the tray app uses to change the
  codec without a UAC prompt. Run once as administrator.

.DESCRIPTION
  Tasks "\QCY MeloBuds\Codec AAC|SBC|LDAC": codec-mode.ps1 as LocalSystem, on demand only (no
  trigger), no power or time limits. Their security descriptor lets the logged-on users run
  them (read + execute) but not change them, so qcytray.exe can start them silently. Anyone
  signed in to this PC can therefore switch the headphones' codec; nothing else is exposed.
#>
param([switch] $Remove)
$ErrorActionPreference = 'Stop'
$p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }

$svc = New-Object -ComObject Schedule.Service
$svc.Connect()
$root = $svc.GetFolder('\')
try { $folder = $svc.GetFolder('\QCY MeloBuds') } catch { $folder = $null }

if ($Remove) {
    if ($folder) {
        foreach ($t in @($folder.GetTasks(1))) { $folder.DeleteTask($t.Name, 0); "removed $($t.Path)" }
        $root.DeleteFolder('QCY MeloBuds', 0)
    }
    return
}
if (-not $folder) { $folder = $root.CreateFolder('QCY MeloBuds') }

$script = Join-Path $PSScriptRoot 'codec-mode.ps1'
$codecExe = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\build\tray\qcycodec.exe'))
# SYSTEM and Administrators: full; Authenticated Users: read + execute (run the task)
$sddl = 'D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;AU)'
foreach ($c in 'AAC', 'SBC', 'LDAC') {
    $def = $svc.NewTask(0)
    $def.RegistrationInfo.Description = "QCY MeloBuds: codec $c (qcytray.exe)"
    $def.Principal.UserId = 'S-1-5-18'          # LocalSystem
    $def.Principal.LogonType = 5                # TASK_LOGON_SERVICE_ACCOUNT
    $def.Principal.RunLevel = 1                 # highest
    $s = $def.Settings
    $s.DisallowStartIfOnBatteries = $false
    $s.StopIfGoingOnBatteries = $false
    $s.ExecutionTimeLimit = 'PT0S'              # LDAC runs until another codec is chosen
    $s.MultipleInstances = 2                    # TASK_INSTANCES_IGNORE_NEW
    $s.Hidden = $true
    $s.AllowHardTerminate = $true
    $a = $def.Actions.Create(0)
    if (Test-Path $codecExe) {
        # native switcher: no PowerShell start-up, about 2-3 s faster per switch
        $a.Path = $codecExe
        $a.Arguments = $c.ToLower()
    } else {
        $a.Path = 'powershell.exe'
        $a.Arguments = "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$script`" -Codec $c"
    }
    # 6 = TASK_CREATE_OR_UPDATE
    [void]$folder.RegisterTaskDefinition("Codec $c", $def, 6, 'S-1-5-18', $null, 5, $sddl)
    "installed \QCY MeloBuds\Codec $c"
}

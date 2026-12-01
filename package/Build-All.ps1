<#
.SYNOPSIS
  Compila o budpanel inteiro e monta o pacote de instalação.

.PARAMETER BtstackRoot
  Checkout do BTstack (https://github.com/bluekitchen/btstack). Obrigatório para o LDAC
  (ldacsvc-bt). Testado no commit 9edb5d8.

.DESCRIPTION
  Precisa do Visual Studio 2022 (ou Build Tools) com "Desenvolvimento para desktop com C++",
  o Windows SDK 10.0.22621+ e CMake + Ninja no PATH (ou um venv com "pip install cmake ninja").
  Saídas: build\tray\qcytray.exe, build\tray\qcycodec.exe, build\cmake\ldacsvc-bt.exe, e o
  pacote dist\budpanel-<versão>.zip (via Build-Package.ps1).
#>
param([Parameter(Mandatory)][string] $BtstackRoot, [switch] $NoPackage)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw 'Visual Studio não encontrado (vswhere.exe).' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio sem as ferramentas de C++ (x64).' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path (Join-Path $BtstackRoot 'src\btstack.h'))) { throw "BTstack não encontrado em $BtstackRoot" }

$tray = Join-Path $repo 'usermode\tray'
$out = Join-Path $repo 'build\tray'
New-Item -ItemType Directory -Force $out | Out-Null
if (-not (Test-Path "$tray\app.ico")) { & "$tray\make-icon.ps1" | Out-Null }

$flags = '/nologo /EHsc /std:c++20 /W3 /utf-8 /O2 /MT /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS'
$script = @"
@echo off
call "$vcvars" >nul || exit /b 1
cd /d "$tray"
rc /nologo /fo "$out\qcytray.res" qcytray.rc || exit /b 1
cd /d "$out"
cl $flags "$tray\qcytray.cpp" qcytray.res /Fe:qcytray.exe /link /SUBSYSTEM:WINDOWS || exit /b 1
cl $flags "$tray\qcycodec.cpp" /Fe:qcycodec.exe /link /SUBSYSTEM:CONSOLE || exit /b 1
cmake -S "$repo" -B "$repo\build\cmake" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DBTSTACK_ROOT="$BtstackRoot" || exit /b 1
cmake --build "$repo\build\cmake" --target ldacsvc-bt || exit /b 1
"@
$cmd = Join-Path $env:TEMP 'budpanel-build.cmd'
Set-Content $cmd $script -Encoding ASCII
cmd /c $cmd
if ($LASTEXITCODE) { throw "Falha na compilação ($LASTEXITCODE)" }
"Compilado: qcytray.exe, qcycodec.exe, ldacsvc-bt.exe"

# Intel firmware for the AX201 (linux-firmware, redistributable): build\firmware
$fw = Join-Path $repo 'build\firmware'
if (-not (Get-ChildItem "$fw\ibt-*.sfi" -ErrorAction SilentlyContinue)) {
    Write-Warning "Coloque em $fw os firmwares Intel ibt-*.sfi/.ddc e LICENCE.ibt_firmware (linux-firmware, pasta intel/)."
}
if (-not $NoPackage) {
    & (Join-Path $PSScriptRoot 'Build-Package.ps1')
    & (Join-Path $PSScriptRoot 'Build-Setup.ps1')
}

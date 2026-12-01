# Run after Build-Package.ps1 creates the versioned ZIP in dist.
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot
$version = (Get-Content "$repo\VERSION" -Raw).Trim()
$zip = "$repo\dist\budpanel-$version.zip"
$exe = "$repo\dist\BudPanel-$version-Setup.exe"
if (!(Test-Path -LiteralPath $zip)) { throw "Falta o pacote $zip" }
$csc = "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
$wpf = Join-Path (Split-Path $csc) 'WPF'
& $csc "/reference:$wpf\PresentationFramework.dll" "/reference:$wpf\PresentationCore.dll" "/reference:$wpf\WindowsBase.dll" /reference:System.Xaml.dll "/resource:$PSScriptRoot\Setup.xaml,setup.xaml" "/resource:$repo\usermode\tray\app.ico,app.ico" /nologo /target:winexe /platform:x64 /codepage:65001 "/out:$exe" "/resource:$zip,payload.zip" "/win32manifest:$PSScriptRoot\Setup.manifest" "/win32icon:$repo\usermode\tray\app.ico" /reference:System.IO.Compression.dll /reference:System.IO.Compression.FileSystem.dll "$PSScriptRoot\Setup.cs"
if ($LASTEXITCODE) { throw "Falha ao compilar o instalador." }
Get-Item -LiteralPath $exe

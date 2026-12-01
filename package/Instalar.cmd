@echo off
rem Instala o QCY MeloBuds. Sem administrador: pede (UAC), espera a instalacao e abre o painel
rem como o usuario (nao elevado). Ja como administrador: roda o Install.ps1 desta pasta.
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs -Wait"
    if exist "%ProgramFiles%\QCY MeloBuds\qcytray.exe" start "" "%ProgramFiles%\QCY MeloBuds\qcytray.exe"
    exit /b
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install.ps1" -NoStart
echo.
pause

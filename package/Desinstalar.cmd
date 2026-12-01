@echo off
rem Desinstala o QCY MeloBuds: pede administrador e roda o Uninstall.ps1 desta pasta.
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
rem copy the script out first: it removes the folder it lives in
copy /y "%~dp0Uninstall.ps1" "%TEMP%\qcy-uninstall.ps1" >nul
powershell -NoProfile -ExecutionPolicy Bypass -File "%TEMP%\qcy-uninstall.ps1"
echo.
pause

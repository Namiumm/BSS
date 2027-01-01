@echo off
title GIGA-BLOOD v4.0.3 Installer
echo Installing GIGA-BLOOD v4.0.3...
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0INSTALL-DESKTOP.ps1" %*
if errorlevel 1 (
    echo.
    echo Installation failed with exit code %errorlevel%.
    pause
    exit /b %errorlevel%
)
echo.
echo GIGA-BLOOD v4.0.3 is installed and running!
timeout /t 3 /nobreak >nul

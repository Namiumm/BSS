@echo off
title GIGA-BLOOD Uninstaller
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Uninstall-GigaBlood.ps1" %*

@echo off
rem Records what MPC-HC/MPC-BE is doing while it closes. See README.md.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Capture-PlayerShutdown.ps1" %*
pause

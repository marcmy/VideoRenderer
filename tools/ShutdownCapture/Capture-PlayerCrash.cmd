@echo off
rem Records where MPC-HC/MPC-BE crashes, even without a crash message. See README.md.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Capture-PlayerCrash.ps1" %*
pause

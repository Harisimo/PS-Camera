@echo off
cd /d "%~dp0"
echo PSCamera install: driver + virtual cameras + app files + optional VB-CABLE mic.
echo One permission prompt will appear - click Yes on it.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\install-all.ps1"
set "RC=%errorlevel%"
echo Finished. Exit code: %RC%
pause
exit /b %RC%

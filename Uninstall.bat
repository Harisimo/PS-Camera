@echo off
cd /d "%~dp0"
echo PSCamera uninstall: removes driver binding, virtual cameras, app files and VB-CABLE (only if we installed it).
echo One permission prompt will appear - click Yes on it.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\uninstall-all.ps1"
set "RC=%errorlevel%"
echo Finished. Exit code: %RC%
pause
exit /b %RC%

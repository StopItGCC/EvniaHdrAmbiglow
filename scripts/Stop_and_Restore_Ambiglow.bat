@echo off
cd /d "%~dp0.."
"%~dp0..\HdrAmbiglow.exe" --stop
timeout /t 1 /nobreak >nul
"%~dp0..\HdrAmbiglow.exe" --restore
pause

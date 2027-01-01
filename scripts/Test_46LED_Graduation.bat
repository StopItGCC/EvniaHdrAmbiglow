@echo off
cd /d "%~dp0.."
echo Running 18-second diagonal graduation test across all LEDs...
"%~dp0..\HdrAmbiglow.exe" --test-46-grad --no-osd-restore
echo Resuming live daemon...
start "" "%~dp0..\HdrAmbiglow.exe"
pause

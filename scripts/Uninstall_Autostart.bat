@echo off
reg delete "HKCU\Software\Microsoft\Windows\CurrentVersion\Run" /v "EvniaHdrAmbiglow" /f >nul 2>&1
echo Removed EvniaHdrAmbiglow autostart entry (if present).
pause

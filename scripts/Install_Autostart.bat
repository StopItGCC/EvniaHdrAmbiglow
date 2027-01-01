@echo off
setlocal
for %%I in ("%~dp0..") do set "APPDIR=%%~fI"
set "EXE=%APPDIR%\HdrAmbiglow.exe"
if not exist "%EXE%" (
    echo ERROR: "%EXE%" not found. Run build.bat first.
    pause
    exit /b 1
)
reg add "HKCU\Software\Microsoft\Windows\CurrentVersion\Run" /v "EvniaHdrAmbiglow" /t REG_SZ /d "\"%EXE%\"" /f
if errorlevel 1 (
    echo ERROR: Failed to register autostart entry.
    pause
    exit /b 1
)
echo Installed HKCU Run autostart for: "%EXE%"
pause

@echo off
setlocal
cd /d "%~dp0"

set "VCVARS="
if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
    for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS if exist "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"

if not defined VCVARS (
    echo ERROR: Could not locate Visual Studio 2022 vcvars64.bat.
    echo Install "Desktop development with C++" or VS 2022 Build Tools.
    exit /b 1
)

call "%VCVARS%"
if errorlevel 1 exit /b 1

echo.
echo [1/2] Building HdrAmbiglow.exe (x64, native WinUSB, zero external DLLs)...
cl /nologo /O2 /EHsc /std:c++17 src\hdr_ambiglow.cpp windowsapp.lib winusb.lib setupapi.lib dxva2.lib ole32.lib /Fe:HdrAmbiglow.exe /link /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup
if errorlevel 1 exit /b 1

echo.
echo [2/2] Building HdrCaptureAnalyzer.exe (x64)...
cl /nologo /O2 /EHsc /std:c++17 src\hdr_capture_analyzer.cpp windowsapp.lib windowscodecs.lib ole32.lib /Fe:HdrCaptureAnalyzer.exe
if errorlevel 1 exit /b 1

del /q *.obj >nul 2>&1
echo.
echo Build succeeded: HdrAmbiglow.exe and HdrCaptureAnalyzer.exe (native x64, zero third-party DLLs).
exit /b 0

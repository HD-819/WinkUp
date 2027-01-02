@echo off
setlocal
cd /d "%~dp0\.."

where cl >nul 2>&1
if errorlevel 1 (
    set "VCVARS="
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "%VSWHERE%" (
        for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
        )
    )
    if not defined VCVARS (
        for %%P in (
            "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\18\Professional\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
            "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        ) do (
            if not defined VCVARS if exist %%P set "VCVARS=%%~P"
        )
    )
    if not defined VCVARS (
        echo [ERROR] Could not locate MSVC vcvars64.bat. Install Visual Studio C++ Build Tools.
        exit /b 1
    )
    call "%VCVARS%" >nul
    if errorlevel 1 (
        echo [ERROR] Failed to initialize MSVC environment.
        exit /b 1
    )
)

if not exist build mkdir build
if not exist dist mkdir dist

echo [1/3] Packing WinkUp_Payload.zip...
if exist build\WinkUp_Payload.zip del /f /q build\WinkUp_Payload.zip
powershell -NoProfile -Command "Compress-Archive -Path 'WinkUp.exe','ui' -DestinationPath 'build\WinkUp_Payload.zip' -CompressionLevel Optimal -Force"
if errorlevel 1 exit /b 1

echo [2/3] Compiling installer resources...
rc /nologo /fo build\setup.res installer\setup.rc
if errorlevel 1 exit /b 1

echo [3/3] Compiling WinkUp_Setup.exe...
cl /nologo /std:c++20 /O2 /MT /EHsc /utf-8 /W3 /DUNICODE /D_UNICODE ^
    installer\setup.cpp build\setup.res ^
    user32.lib gdi32.lib shell32.lib ole32.lib comctl32.lib advapi32.lib ^
    /Fe:dist\WinkUp_Setup.exe /Fobuild\ /link /SUBSYSTEM:WINDOWS

if errorlevel 1 exit /b 1

echo [OK] Installer created: dist\WinkUp_Setup.exe
dir dist\WinkUp_Setup.exe

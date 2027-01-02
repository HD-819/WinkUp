@echo off
setlocal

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
        echo [ERROR] Failed to initialize MSVC vcvars64 environment.
        exit /b 1
    )
)

if not exist build mkdir build

echo [1/3] Compiling SQLite3 amalgamation...
if not exist build\sqlite3.obj (
    cl /nologo /O2 /MT /c /DSQLITE_THREADSAFE=1 /DSQLITE_ENABLE_FTS5 third_party\sqlite\sqlite3.c /Fobuild\sqlite3.obj
    if errorlevel 1 exit /b 1
)

echo [2/3] Compiling WinkUp resources...
rc /nologo /fo build\app.res src\app.rc
if errorlevel 1 exit /b 1

echo [3/3] Compiling WinkUp C++20 sources...
cl /nologo /std:c++20 /O2 /MT /EHsc /utf-8 /W3 /DUNICODE /D_UNICODE /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR ^
    /Ithird_party\webview2 /Ithird_party\sqlite /Ithird_party\json ^
    src\main.cpp src\storage.cpp src\dict_manager.cpp src\selection.cpp src\hook.cpp src\webview_host.cpp src\ocr.cpp src\updater.cpp ^
    build\app.res build\sqlite3.obj third_party\webview2\WebView2LoaderStatic.lib ^
    user32.lib gdi32.lib msimg32.lib shell32.lib comdlg32.lib ole32.lib oleaut32.lib advapi32.lib dwmapi.lib winhttp.lib bcrypt.lib psapi.lib shlwapi.lib version.lib ^
    /Fe:WinkUp.exe /Fobuild\ /link /SUBSYSTEM:WINDOWS

if errorlevel 1 exit /b 1

echo [OK] Build succeeded: WinkUp.exe
dir WinkUp.exe

@echo off
setlocal EnableExtensions

for %%I in ("%~dp0..") do set "REPO_ROOT=%%~fI"
set "OUT_DIR=%REPO_ROOT%\release"
set "OBJ_DIR=%REPO_ROOT%\build_tmp"

if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
if not exist "%OBJ_DIR%" mkdir "%OBJ_DIR%"

where cl.exe >nul 2>nul
if %ERRORLEVEL% EQU 0 goto :compile

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] cl.exe not found in PATH and vswhere.exe was not found.
    echo Install Visual Studio Build Tools with "Desktop development with C++".
    exit /b 1
)

set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    set "VSINSTALL=%%i"
)
if "%VSINSTALL%"=="" (
    echo [ERROR] Visual Studio C++ x64 build tools not found.
    echo Install the "Desktop development with C++" workload in Visual Studio Installer.
    exit /b 1
)

if not exist "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" (
    echo [ERROR] vcvars64.bat not found under "%VSINSTALL%".
    exit /b 1
)

call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if %ERRORLEVEL% NEQ 0 (
    echo [ERROR] Failed to initialize MSVC x64 environment.
    exit /b 1
)

:compile
pushd "%OBJ_DIR%"
cl /nologo /O2 /LD /std:c++20 /EHa /W3 "%REPO_ROOT%\mod\gta6_localization.cpp" /Fe:"%OUT_DIR%\GTA6 Localization.dll" /Fo:"%OBJ_DIR%\gta6_localization.obj" /link /IMPLIB:"%OBJ_DIR%\gta6_localization.lib" user32.lib
set "ERR=%ERRORLEVEL%"
popd

if %ERR% EQU 0 (
    echo Built "%OUT_DIR%\GTA6 Localization.dll"
)
exit /b %ERR%

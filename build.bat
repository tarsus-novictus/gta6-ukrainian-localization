@echo off
setlocal EnableExtensions

cd /d "%~dp0"

echo [1/2] Building release\uk_UA.locdb...
python "%~dp0build_locdb.py" %*
if %ERRORLEVEL% NEQ 0 (
    echo [ERROR] Failed to build .locdb. Make sure Python 3.10+ is installed and translations\ contains JSON files.
    exit /b %ERRORLEVEL%
)

echo.
echo [2/2] Building release\GTA6 Localization.dll...
call "%~dp0mod\build.cmd"
if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [WARN] Could not compile GTA6 Localization.dll ^(Visual Studio C++ Build Tools required^).
    echo        uk_UA.locdb is already ready in release\
    exit /b %ERRORLEVEL%
)

echo.
echo ========================================================================
echo Build complete! Ready in release\:
echo   release\GTA6 Localization.dll
echo   release\uk_UA.locdb
echo   release\README.txt
echo.
echo Copy GTA6 Localization.dll and uk_UA.locdb into your Larp\mods\ folder.
echo ========================================================================
exit /b 0

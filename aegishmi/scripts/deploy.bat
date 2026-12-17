@echo off
setlocal EnableDelayedExpansion

rem =============================================================================
rem Deploy script: scripts\deploy.bat
rem Collects build outputs + Qt runtime + third-party DLLs + configs + translations
rem into dist. Paths are auto-detected; override with env vars if needed:
rem   AEGIS_QT_BIN   directory containing windeployqt.exe
rem   AEGIS_SRC_BIN  build output bin directory (default build-mingw\bin or build\bin)
rem =============================================================================
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "DIST=%ROOT%\dist"

rem ---- locate build output directory ----
set "SRC=%AEGIS_SRC_BIN%"
if not defined SRC (
    if exist "%ROOT%\build-mingw\bin\aegis_hmi.exe" set "SRC=%ROOT%\build-mingw\bin"
)
if not defined SRC (
    if exist "%ROOT%\build\bin\aegis_hmi.exe" set "SRC=%ROOT%\build\bin"
)
if not defined SRC (
    echo [error] aegis_hmi.exe not found. Run scripts\build.bat first.
    exit /b 1
)
if not exist "%SRC%\aegis_sim.exe" (
    echo [error] aegis_sim.exe not found in %SRC%. Run scripts\build.bat first.
    exit /b 1
)
for %%I in ("%SRC%\..") do set "BUILD_ROOT=%%~fI"

rem ---- locate Qt bin: CMakeCache Qt6_DIR first, then common install locations ----
set "QT_BIN=%AEGIS_QT_BIN%"
set "CACHE=%BUILD_ROOT%\CMakeCache.txt"
set "QT_DIR="
if not defined QT_BIN if exist "%CACHE%" (
    for /f "tokens=2 delims==" %%Q in ('findstr /b /c:"Qt6_DIR:PATH=" "%CACHE%"') do if not defined QT_DIR set "QT_DIR=%%Q"
)
if not defined QT_BIN if defined QT_DIR (
    for %%P in ("!QT_DIR!\..\..\..") do if exist "%%~fP\bin\windeployqt.exe" set "QT_BIN=%%~fP\bin"
)
if not defined QT_BIN (
    for /d %%Q in ("C:\Qt\*\mingw_64" "C:\Qt\*\msvc*_64" "D:\Qt\*\mingw_64" "D:\Qt\*\msvc*_64") do (
        if not defined QT_BIN if exist "%%~Q\bin\windeployqt.exe" set "QT_BIN=%%~Q\bin"
    )
)
if not defined QT_BIN (
    echo [error] windeployqt.exe not found. Set AEGIS_QT_BIN to the Qt bin directory.
    exit /b 1
)

rem ---- compiler runtime bin (needed by windeployqt --compiler-runtime) ----
set "MINGW_BIN=%AEGIS_MINGW_BIN%"
set "CXX_EXE="
if not defined MINGW_BIN if exist "%CACHE%" (
    for /f "tokens=2 delims==" %%C in ('findstr /b /c:"CMAKE_CXX_COMPILER:FILEPATH=" "%CACHE%"') do if not defined CXX_EXE set "CXX_EXE=%%C"
)
if not defined MINGW_BIN if defined CXX_EXE (
    for %%P in ("!CXX_EXE!") do set "MINGW_BIN=%%~dpP"
)
if not defined MINGW_BIN (
    for /d %%M in ("C:\Qt\Tools\mingw*_64" "D:\Qt\Tools\mingw*_64") do (
        if not defined MINGW_BIN if exist "%%~M\bin\g++.exe" set "MINGW_BIN=%%~M\bin"
    )
)
set "PATH=%QT_BIN%;%PATH%"
if defined MINGW_BIN set "PATH=%MINGW_BIN%;%PATH%"

echo [info] src : %SRC%
echo [info] qt  : %QT_BIN%

rem ---- recreate a clean dist folder ----
if exist "%DIST%" rmdir /s /q "%DIST%"
mkdir "%DIST%"

copy /y "%SRC%\aegis_hmi.exe" "%DIST%\" >nul || exit /b 1
copy /y "%SRC%\aegis_sim.exe" "%DIST%\" >nul || exit /b 1
if exist "%SRC%\aegis_linkcheck.exe" copy /y "%SRC%\aegis_linkcheck.exe" "%DIST%\" >nul

rem third-party runtime DLLs (required when OPC UA / Modbus are built as shared libs)
if exist "%SRC%\libopen62541.dll" copy /y "%SRC%\libopen62541.dll" "%DIST%\" >nul
if exist "%SRC%\libmodbus.dll" copy /y "%SRC%\libmodbus.dll" "%DIST%\" >nul

rem UI translations (<exe>/translations/*.qm)
if exist "%SRC%\translations" xcopy /E /I /Y "%SRC%\translations" "%DIST%\translations" >nul

rem windeployqt collects Qt DLLs, plugins and compiler runtime
"%QT_BIN%\windeployqt.exe" --release --no-translations --compiler-runtime "%DIST%\aegis_hmi.exe"
if errorlevel 1 (
    echo [error] windeployqt failed for aegis_hmi
    exit /b 1
)
"%QT_BIN%\windeployqt.exe" --release --no-translations --compiler-runtime "%DIST%\aegis_sim.exe"
if errorlevel 1 (
    echo [error] windeployqt failed for aegis_sim
    exit /b 1
)

rem example configs (device fleets / test flows)
if exist "%ROOT%\configs" xcopy /E /I /Y "%ROOT%\configs" "%DIST%\configs" >nul

echo DEPLOY_OK

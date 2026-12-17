@echo off
setlocal EnableDelayedExpansion

rem =============================================================================
rem Build script: scripts\build.bat [Release^|Debug]
rem Toolchain paths are auto-detected; override with env vars if needed:
rem   AEGIS_QT_DIR     Qt kit directory (contains lib\cmake\Qt6)
rem   AEGIS_MINGW_BIN  MinGW bin directory (contains g++.exe)
rem   AEGIS_CMAKE      full path to cmake.exe
rem   AEGIS_NINJA      full path to ninja.exe
rem   AEGIS_PYTHON     full path to python.exe (needed when OPC UA/open62541 is enabled)
rem MSVC + MSVC Qt is preferred when Visual Studio is installed, else MinGW.
rem =============================================================================
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "BUILD_TYPE=%~1"
if "%BUILD_TYPE%"=="" set "BUILD_TYPE=Release"

rem ---- locate Python 3 (open62541 code generation needs it) ----
set "PY_EXE=%AEGIS_PYTHON%"
if not defined PY_EXE (
    for /f "delims=" %%P in ('where python 2^>nul') do (
        if not defined PY_EXE (
            "%%P" -c "import sys" >nul 2>nul
            if not errorlevel 1 set "PY_EXE=%%P"
        )
    )
)
if not defined PY_EXE (
    for /d %%D in ("%LOCALAPPDATA%\Programs\Python\Python3*" "C:\Python3*") do (
        if not defined PY_EXE if exist "%%~D\python.exe" set "PY_EXE=%%~D\python.exe"
    )
)
set "PY_ARG="
if defined PY_EXE set "PY_ARG="-DPython3_EXECUTABLE=%PY_EXE%""
if defined PY_EXE echo [info] Python: %PY_EXE%

rem ---- locate cmake ----
set "CMAKE_EXE=%AEGIS_CMAKE%"
if not defined CMAKE_EXE (
    for /f "delims=" %%C in ('where cmake 2^>nul') do if not defined CMAKE_EXE set "CMAKE_EXE=%%C"
)
if not defined CMAKE_EXE (
    for %%C in ("C:\Qt\Tools\CMake_64\bin\cmake.exe" "D:\Qt\Tools\CMake_64\bin\cmake.exe" "C:\Program Files\CMake\bin\cmake.exe") do (
        if not defined CMAKE_EXE if exist "%%~C" set "CMAKE_EXE=%%~C"
    )
)
if not defined CMAKE_EXE (
    echo [error] cmake not found. Install CMake or set AEGIS_CMAKE.
    exit /b 1
)

rem ---- locate ninja (prepended to PATH for cmake -G Ninja) ----
set "NINJA_EXE=%AEGIS_NINJA%"
if not defined NINJA_EXE (
    for /f "delims=" %%N in ('where ninja 2^>nul') do if not defined NINJA_EXE set "NINJA_EXE=%%N"
)
if not defined NINJA_EXE (
    for %%N in ("C:\Qt\Tools\Ninja\ninja.exe" "D:\Qt\Tools\Ninja\ninja.exe") do (
        if not defined NINJA_EXE if exist "%%~N" set "NINJA_EXE=%%~N"
    )
)
if not defined NINJA_EXE (
    echo [error] ninja not found. Install Ninja or set AEGIS_NINJA.
    exit /b 1
)
for %%N in ("%NINJA_EXE%") do set "PATH=%%~dpN;%PATH%"

rem ---- detect Visual Studio (used only when installed) ----
set "VSDEVCMD="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VS_INSTALL="
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%V in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do if not defined VS_INSTALL set "VS_INSTALL=%%V"
)
if defined VS_INSTALL if exist "%VS_INSTALL%\Common7\Tools\VsDevCmd.bat" set "VSDEVCMD=%VS_INSTALL%\Common7\Tools\VsDevCmd.bat"

rem ---- locate Qt (kit must provide SerialPort/Widgets, otherwise skip it) ----
if not defined AEGIS_QT_DIR if defined VSDEVCMD (
    for /d %%Q in ("C:\Qt\6.12.1\msvc2022_64" "C:\Qt\6.8.3\msvc2022_64" "D:\Qt\6.8.3\msvc2022_64"
                   "C:\Qt\*\msvc*_64" "D:\Qt\*\msvc*_64") do (
        if not defined AEGIS_QT_DIR if exist "%%~Q\lib\cmake\Qt6SerialPort\Qt6SerialPortConfig.cmake" if exist "%%~Q\lib\cmake\Qt6Widgets\Qt6WidgetsConfig.cmake" set "AEGIS_QT_DIR=%%~Q"
    )
)
if not defined AEGIS_QT_DIR (
    for /d %%Q in ("C:\Qt\6.12.1\mingw_64" "C:\Qt\6.8.3\mingw_64" "D:\Qt\6.8.3\mingw_64"
                   "C:\Qt\*\mingw_64" "D:\Qt\*\mingw_64") do (
        if not defined AEGIS_QT_DIR if exist "%%~Q\lib\cmake\Qt6SerialPort\Qt6SerialPortConfig.cmake" if exist "%%~Q\lib\cmake\Qt6Widgets\Qt6WidgetsConfig.cmake" set "AEGIS_QT_DIR=%%~Q"
    )
)
if not defined AEGIS_QT_DIR (
    echo [error] usable Qt6 kit not found. Set AEGIS_QT_DIR to a Qt kit directory, e.g. C:\Qt\6.12.1\mingw_64
    exit /b 1
)
for %%Q in ("%AEGIS_QT_DIR%") do set "AEGIS_QT_DIR=%%~fQ"
rem use MSVC only when both VS and an MSVC Qt kit are available
set "QT_IS_MSVC="
for %%Q in ("%AEGIS_QT_DIR%") do echo %%~nxQ | findstr /i /c:"msvc" >nul
if not errorlevel 1 if defined VSDEVCMD set "QT_IS_MSVC=1"

if defined QT_IS_MSVC (
    call "%VSDEVCMD%" -arch=amd64 -host_arch=amd64 >nul
    set "BUILD_DIR=%ROOT%\build"
    goto :msvc
)
goto :mingw

:msvc
echo [info] using MSVC toolchain
echo [info] Qt: %AEGIS_QT_DIR%
"%CMAKE_EXE%" -S "%ROOT%" -B "%BUILD_DIR%" -G Ninja ^
      "-DCMAKE_BUILD_TYPE=%BUILD_TYPE%" ^
      "-DCMAKE_PREFIX_PATH=%AEGIS_QT_DIR%" ^
      "-DCMAKE_MAKE_PROGRAM=%NINJA_EXE%" %PY_ARG%
if errorlevel 1 exit /b 1
goto :build

:mingw
if not defined AEGIS_MINGW_BIN (
    for %%M in ("C:\Qt\Tools\mingw1510_64\bin" "C:\Qt\Tools\mingw1310_64\bin" "D:\Qt\Tools\mingw1310_64\bin") do (
        if not defined AEGIS_MINGW_BIN if exist "%%~M\g++.exe" set "AEGIS_MINGW_BIN=%%~M"
    )
)
if not defined AEGIS_MINGW_BIN (
    for /d %%M in ("C:\Qt\Tools\mingw*_64" "D:\Qt\Tools\mingw*_64") do (
        if not defined AEGIS_MINGW_BIN if exist "%%~M\bin\g++.exe" set "AEGIS_MINGW_BIN=%%~M\bin"
    )
)
if not defined AEGIS_MINGW_BIN (
    echo [error] MinGW not found. Set AEGIS_MINGW_BIN to the MinGW bin directory.
    exit /b 1
)
echo [info] using MinGW toolchain
echo [info] Qt: %AEGIS_QT_DIR%
echo [info] MinGW: %AEGIS_MINGW_BIN%
set "PATH=%AEGIS_MINGW_BIN%;%PATH%"
set "BUILD_DIR=%ROOT%\build-mingw"
"%CMAKE_EXE%" -S "%ROOT%" -B "%BUILD_DIR%" -G Ninja ^
      "-DCMAKE_BUILD_TYPE=%BUILD_TYPE%" ^
      "-DCMAKE_PREFIX_PATH=%AEGIS_QT_DIR%" ^
      "-DCMAKE_C_COMPILER=%AEGIS_MINGW_BIN%\gcc.exe" ^
      "-DCMAKE_CXX_COMPILER=%AEGIS_MINGW_BIN%\g++.exe" ^
      "-DCMAKE_MAKE_PROGRAM=%NINJA_EXE%" %PY_ARG%
if errorlevel 1 exit /b 1
goto :build

:build
"%CMAKE_EXE%" --build "%BUILD_DIR%"
if errorlevel 1 exit /b 1
echo BUILD_OK

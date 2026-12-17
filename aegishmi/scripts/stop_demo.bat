@echo off
setlocal
rem Stop HMI and all simulator processes.
set "PS_EXE="
for /f "delims=" %%P in ('where pwsh 2^>nul') do if not defined PS_EXE set "PS_EXE=%%P"
if not defined PS_EXE for /f "delims=" %%P in ('where powershell 2^>nul') do if not defined PS_EXE set "PS_EXE=%%P"
if not defined PS_EXE (
    echo [error] PowerShell not found.
    if "%~1"=="" pause
    exit /b 1
)
call "%PS_EXE%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0start_demo10.ps1" -Stop
set "RC=%ERRORLEVEL%"
if "%~1"=="" pause
exit /b %RC%

@echo off
setlocal
rem Launcher for start_demo10.ps1. Prefers PowerShell 7 (pwsh), falls back to Windows PowerShell.
rem Extra arguments are passed through, e.g.: start_demo10.bat -NoHmi -SkipCheck
set "PS_EXE="
for /f "delims=" %%P in ('where pwsh 2^>nul') do if not defined PS_EXE set "PS_EXE=%%P"
if not defined PS_EXE for /f "delims=" %%P in ('where powershell 2^>nul') do if not defined PS_EXE set "PS_EXE=%%P"
if not defined PS_EXE (
    echo [error] PowerShell not found.
    if "%~1"=="" pause
    exit /b 1
)
call "%PS_EXE%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0start_demo10.ps1" %*
set "RC=%ERRORLEVEL%"
if "%~1"=="" pause
exit /b %RC%

@echo off
rem =============================================================
rem build.bat - batch wrapper for build.ps1
rem
rem Usage:
rem   script\build.bat              Release build
rem   script\build.bat Debug        Debug build
rem   script\build.bat -Clean       clean and rebuild
rem   script\build.bat -CleanOnly   clean only
rem
rem All arguments are forwarded to build.ps1. Runs with
rem -ExecutionPolicy Bypass so it works on Restricted systems.
rem =============================================================
setlocal
set "SCRIPT_DIR=%~dp0"

where powershell >nul 2>nul
if errorlevel 1 (
    echo [build.bat] powershell.exe not found in PATH.
    exit /b 1
)

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%build.ps1" %*
exit /b %errorlevel%

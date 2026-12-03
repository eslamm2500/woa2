@echo off
cd /d "%~dp0"
net session >nul 2>&1
if %errorlevel% equ 0 goto :elevated
set "PIPA_SELF=%~f0"
if "%~1"=="" (
  powershell -NoProfile -Command "Start-Process -FilePath $env:PIPA_SELF -Verb RunAs"
  exit /b
)
set "PIPA_ARGS=%*"
powershell -NoProfile -Command "Start-Process -FilePath $env:PIPA_SELF -ArgumentList $env:PIPA_ARGS -Verb RunAs"
exit /b
:elevated
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0collect_pipa_diag.ps1" %*

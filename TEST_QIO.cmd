@echo off
setlocal DisableDelayedExpansion
pushd "%~dp0" || exit /b 1
echo USB install rc10 QIO on COM5. Close monitor. Back up settings and archives first.
echo Replaces bootloader, partition table, OTA selection and application.
choice /C YN /N /M "Install and record 40 seconds on COM5? [Y/N] "
if not "%errorlevel%"=="1" goto end
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0FLASH.ps1" COM5
if errorlevel 1 goto end
set "PY=C:\Espressif\python_env\idf5.5_py3.14_env\Scripts\python.exe"
if not exist "%PY%" set "PY=python"
"%PY%" capture.py COM5 QIO_rc10
if errorlevel 1 echo Capture failed. Run MONITOR.cmd on COM5.
:end
popd
pause

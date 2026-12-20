@echo off
setlocal DisableDelayedExpansion
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0FLASH.ps1" "%~1"
set "RESULT=%ERRORLEVEL%"
echo.
pause
exit /b %RESULT%

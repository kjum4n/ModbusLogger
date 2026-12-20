@echo off
setlocal
set "IDF_PATH=C:\Espressif\frameworks\esp-idf-v5.5.5"
set "IDF_TOOLS_PATH=C:\Espressif"
set "HOME=C:\EspressifHome"
set "PROJECT=C:\ESP32\ModbusLogger"
set "PATH=C:\Espressif\tools\idf-git\2.44.0\cmd;%PATH%"
if not exist "%PROJECT%\CMakeLists.txt" (
  echo Project not found: %PROJECT%
  pause
  exit /b 1
)
set "PORT=%~1"
if "%PORT%"=="" (
  set /p "PORT=Enter ESP32 COM port [COM5]: "
)
if "%PORT%"=="" set "PORT=COM5"
echo Project: %PROJECT%
echo Port: %PORT%
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; $env:IDF_PATH='C:\Espressif\frameworks\esp-idf-v5.5.5'; $env:IDF_TOOLS_PATH='C:\Espressif'; $env:HOME='C:\EspressifHome'; $env:PATH='C:\Espressif\tools\idf-git\2.44.0\cmd;' + $env:PATH; & ($env:IDF_PATH + '\export.ps1'); if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { exit $LASTEXITCODE }; Set-Location 'C:\ESP32\ModbusLogger'; idf.py -p '%PORT%' monitor"
echo.
echo Monitor ended. Press any key to close.
pause >nul

@echo off
cd /d "%~dp0"
where dotnet >nul 2>nul || (echo Install .NET 8 SDK from https://dotnet.microsoft.com/download/dotnet/8.0 & pause & exit /b 1)
dotnet publish ModbusWirelessBridge.csproj -c Release -r win-x64 --self-contained true -p:PublishSingleFile=true -o publish
if errorlevel 1 (echo BUILD FAILED & pause & exit /b 1)
echo EXE: %~dp0publish\ModbusWirelessBridge.exe
pause

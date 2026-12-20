$ErrorActionPreference = 'Stop'
$env:IDF_PATH = 'C:\Espressif\frameworks\esp-idf-v5.5.5'
$env:IDF_TOOLS_PATH = 'C:\Espressif'
$env:HOME = 'C:\EspressifHome'
$env:PATH = 'C:\Espressif\tools\idf-git\2.44.0\cmd;' + $env:PATH
if(-not (Test-Path "$env:IDF_PATH\export.ps1")){throw "ESP-IDF not found: $env:IDF_PATH"}
& "$env:IDF_PATH\export.ps1"
if($LASTEXITCODE -ne 0){throw 'ESP-IDF export failed'}
$ProjectPath = 'C:\ESP32\ModbusLogger'
if(-not (Test-Path (Join-Path $ProjectPath 'CMakeLists.txt'))){throw "Project not found: $ProjectPath. Extract archive into C:\ESP32, creating folder ModbusLogger."}
Set-Location $ProjectPath
Write-Host ('*** Modbus Logger v' + (Get-Content (Join-Path $ProjectPath 'VERSION.txt') -Raw).Trim() + ' ***') -ForegroundColor Cyan
Write-Host ('Project: ' + (Get-Location).Path)
& python "$env:IDF_PATH\tools\idf.py" --version
if($LASTEXITCODE -ne 0){throw 'ESP-IDF Python unavailable'}
# set-target triggers fullclean; only needed on first configuration.
if(-not (Test-Path (Join-Path $ProjectPath 'sdkconfig'))){
    & python "$env:IDF_PATH\tools\idf.py" set-target esp32s3
    if($LASTEXITCODE -ne 0){throw 'set-target failed'}
} else {
    Write-Host 'Existing sdkconfig: skipping set-target/fullclean'
}
& python "$env:IDF_PATH\tools\idf.py" build
if($LASTEXITCODE -ne 0){throw 'Build failed'}
Write-Host ('BUILD SUCCESS: v' + (Get-Content (Join-Path $ProjectPath 'VERSION.txt') -Raw).Trim()) -ForegroundColor Green

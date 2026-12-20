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
if(Test-Path 'sdkconfig'){
    $cfg = Get-Content 'sdkconfig'
    foreach($line in @('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"','CONFIG_LOGGER_STA=y','CONFIG_LOGGER_OTA=y','CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y','CONFIG_SPIRAM=y','CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y')){
        if($cfg -notcontains $line){throw "Old or incompatible sdkconfig: $line missing. Use a fresh project folder."}
    }
}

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

$bin = Join-Path $ProjectPath 'build\esp32_modbus_logger.bin'
if(!(Test-Path $bin)){throw "Missing application binary"}
Write-Host ("OTA application: " + $bin)
Get-FileHash -Algorithm SHA256 $bin

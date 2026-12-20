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

$version = (Get-Content (Join-Path $ProjectPath 'VERSION.txt') -Raw).Trim()
Write-Host ('*** Modbus Logger v' + $version + ' ***') -ForegroundColor Cyan
Write-Host ('Project: ' + (Get-Location).Path)
& python "$env:IDF_PATH\tools\idf.py" --version
if($LASTEXITCODE -ne 0){throw 'ESP-IDF Python unavailable'}
$port = Read-Host 'Enter ESP32 COM port (e.g. COM5)'
if($port -notmatch '^COM[0-9]+$'){throw 'Invalid COM port'}
& python "$env:IDF_PATH\tools\idf.py" -p $port flash
if($LASTEXITCODE -ne 0){throw 'Flash failed'}
Write-Host ('FLASH SUCCESS: v' + $version + '; connect to WiFi and check /api/status') -ForegroundColor Green

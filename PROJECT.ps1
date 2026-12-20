param(
    [Parameter(Mandatory=$true)][ValidateSet('build','flash','monitor')][string]$Action,
    [string]$Port
)
$ErrorActionPreference = 'Stop'
$source = $PSScriptRoot
$version = (Get-Content -LiteralPath (Join-Path $source 'VERSION.txt') -Raw).Trim()
Write-Host "Modbus Logger $version | Source: $source" -ForegroundColor Cyan
$files = @('CMakeLists.txt','VERSION.txt','partitions.csv','partitions_ota.csv','sdkconfig.defaults')
$files += @(Get-ChildItem -LiteralPath (Join-Path $source 'main') -File | Where-Object {
    $_.Extension -in '.c','.h','.inc','.html','.yml' -or $_.Name -in 'CMakeLists.txt','Kconfig.projbuild'
} | Sort-Object Name | ForEach-Object { 'main\' + $_.Name })
$vendor = Join-Path $source 'components'
foreach($component in @('led_strip','usb_host_cdc_acm','usb_host_ftdi_vcp','usb_host_msc')){
    if(!(Test-Path -LiteralPath (Join-Path $vendor "$component\CMakeLists.txt"))){
        throw "Incomplete offline package: components\$component missing. Extract the full ZIP."
    }
}
$files += @(Get-ChildItem -LiteralPath $vendor -Recurse -File -Force | Sort-Object FullName |
    ForEach-Object { $_.FullName.Substring($source.Length + 1) })
$hashes = foreach($name in $files){
    $file = Join-Path $source $name
    $name + ':' + (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash
}
$sha = [System.Security.Cryptography.SHA256]::Create()
try {
    $key = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes(($hashes -join "|")))).Replace('-','').Substring(0,20)
} finally { $sha.Dispose() }

# Never import sdkconfig, build, managed_components or locks from an older checkout.
$cache = $env:MODBUS_BUILD_ROOT
if(!$cache){ $cache = Join-Path $env:LOCALAPPDATA 'ModbusLogger' }
if($cache -notmatch '^[a-zA-Z]:[\\/][a-zA-Z0-9_./\\-]+$'){
    $cache = Join-Path $env:SystemDrive 'ModbusLoggerBuild'
}
$work = Join-Path $cache $key
$null = [IO.Directory]::CreateDirectory((Join-Path $work 'main'))
foreach($name in $files){
    $src = Join-Path $source $name
    $dst = Join-Path $work $name
    $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dst))
    if(!(Test-Path -LiteralPath $dst) -or (Get-FileHash -LiteralPath $dst).Hash -ne (Get-FileHash -LiteralPath $src).Hash){
        Copy-Item -LiteralPath $src -Destination $dst -Force
    }
}
Write-Host "Build directory: $work"
if(Test-Path -LiteralPath (Join-Path $source 'sdkconfig')){
    Write-Host 'Original sdkconfig preserved and ignored. Using OTA + AP defaults.'
}
$required = @('CONFIG_IDF_TARGET="esp32s3"','CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"',
    'CONFIG_LOGGER_OTA=y','CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y',
    'CONFIG_ESPTOOLPY_FLASHMODE_QIO=y','CONFIG_SPIRAM_SPEED_40M=y','CONFIG_SPIRAM_MODE_OCT=y','CONFIG_ESPTOOLPY_FLASHFREQ_40M=y','CONFIG_SPIRAM_MEMTEST=y','CONFIG_SPIRAM=y')
function Assert-LoggerConfiguration {
    $cfg = Get-Content -LiteralPath (Join-Path $work 'sdkconfig')
    foreach($entry in $required){
        if($cfg -notcontains $entry){throw "Generated sdkconfig is missing $entry. Flash blocked. Cache: $work"}
    }
}
Push-Location -LiteralPath $work
try {
    if(!$env:IDF_PATH){$env:IDF_PATH='C:\Espressif\frameworks\esp-idf-v5.5.5'}
    if(!$env:IDF_TOOLS_PATH -and (Test-Path 'C:\Espressif\tools')){$env:IDF_TOOLS_PATH='C:\Espressif'}
    if(Test-Path 'C:\EspressifHome'){$env:HOME='C:\EspressifHome'}
    $env:PATH='C:\Espressif\tools\idf-git\2.44.0\cmd;'+$env:PATH
    $export=Join-Path $env:IDF_PATH 'export.ps1'
    if(!(Test-Path -LiteralPath $export)){throw "ESP-IDF not found: $export"}
    & $export
    if($LASTEXITCODE -and $LASTEXITCODE -ne 0){throw 'ESP-IDF export failed'}
    $idf=Join-Path $env:IDF_PATH 'tools\idf.py'
    $env:IDF_COMPONENT_MANAGER='0'
    Write-Host 'Offline ESP-IDF build: using bundled components'
    $env:IDF_TARGET='esp32s3'
    $env:SDKCONFIG_DEFAULTS='sdkconfig.defaults'
    if($Action -ne 'monitor'){
        & python $idf build
        if($LASTEXITCODE -ne 0){throw 'Build failed'}
        Assert-LoggerConfiguration
        $bin=Join-Path $work 'build\esp32_modbus_logger.bin'
        if(!(Test-Path -LiteralPath $bin)){throw 'Application binary missing'}
        $out=Join-Path $source "firmware-$version"
        $null=[IO.Directory]::CreateDirectory($out)
        Copy-Item -LiteralPath $bin -Destination $out -Force
        Write-Host "BUILD SUCCESS | OTA application only: $out\esp32_modbus_logger.bin" -ForegroundColor Green
    }
    if($Action -ne 'build'){
        if(!$Port){$Port=Read-Host 'Enter ESP32 COM port (e.g. COM5)'}
        if($Port -notmatch '^COM[0-9]+$'){throw 'Invalid COM port'}
        if($Action -eq 'flash'){Assert-LoggerConfiguration}
        & python $idf -p $Port $Action
        if($LASTEXITCODE -ne 0){throw "$Action failed"}
        if($Action -eq 'flash'){Write-Host "FLASH SUCCESS: $version" -ForegroundColor Green}
    }
} finally { Pop-Location }

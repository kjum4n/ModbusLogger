$ErrorActionPreference='Stop'
$repo=Split-Path $PSScriptRoot
$test=Join-Path $env:RUNNER_TEMP '7. Мои разработки\!\ModbusLogger'
$null=[IO.Directory]::CreateDirectory($test)
foreach($f in @('BUILD.ps1','FLASH.ps1','MONITOR.ps1','PROJECT.ps1','BUILD.cmd','components','main','CMakeLists.txt','VERSION.txt','sdkconfig.defaults','partitions.csv','partitions_ota.csv')){
    Copy-Item -LiteralPath (Join-Path $repo $f) -Destination $test -Recurse
}
$env:IDF_PATH=Join-Path $env:RUNNER_TEMP 'mock-idf'
$env:MODBUS_BUILD_ROOT=Join-Path $env:RUNNER_TEMP 'logger-work'
$null=[IO.Directory]::CreateDirectory((Join-Path $env:IDF_PATH 'tools'))
Set-Content (Join-Path $env:IDF_PATH 'export.ps1') -Value 'Write-Host "Mock ESP-IDF"' -Encoding ASCII
@'
import pathlib,sys
p=pathlib.Path
if sys.argv[-1]=='build':
    import os
    assert os.environ['IDF_COMPONENT_MANAGER']=='0'
    for name in ('led_strip','usb_host_cdc_acm','usb_host_ftdi_vcp','usb_host_msc'):
        assert (p('components')/name/'CMakeLists.txt').is_file()
        assert any((p('components')/name).rglob('*.h'))
    assert p("main/main.c").exists()
    assert not p("sdkconfig").exists() or 'old' not in p("sdkconfig").read_text()
    p("sdkconfig").write_bytes(p("sdkconfig.defaults").read_bytes())
    p("build").mkdir(exist_ok=True)
    p("build/esp32_modbus_logger.bin").write_bytes(b'test')
else:
    assert sys.argv[1:3]==['-p','COM5']
    assert sys.argv[-1] in ('flash','monitor')
    p(sys.argv[-1]+'.ok').touch()
'@ | Set-Content (Join-Path $env:IDF_PATH 'tools\idf.py') -Encoding ASCII
Set-Content -LiteralPath (Join-Path $test 'sdkconfig') -Value 'old'
Push-Location -LiteralPath $test
try {
    cmd.exe /d /v:off /c 'BUILD.cmd <NUL'
    if($LASTEXITCODE -ne 0){throw "BUILD.cmd failed"}
    foreach($f in 'FLASH.ps1','MONITOR.ps1'){ & (Join-Path $test $f) COM5 }
    if((Get-Content -LiteralPath (Join-Path $test 'sdkconfig')) -ne 'old'){throw 'Source sdkconfig changed'}
    foreach($f in 'flash.ok','monitor.ok'){
        if(!(Get-ChildItem -Path $env:MODBUS_BUILD_ROOT -Recurse -Filter $f)){throw "Missing $f"}
    }
} finally {Pop-Location}

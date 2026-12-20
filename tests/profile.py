from pathlib import Path
import csv
cfg=Path('sdkconfig.defaults').read_text().splitlines()
for key in ('LOGGER_OTA','BOOTLOADER_APP_ROLLBACK_ENABLE','SPIRAM'):
    assert 'CONFIG_'+key+'=y' in cfg
assert 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"' in cfg
for k in ['ESPTOOLPY_FLASHMODE_QIO','ESPTOOLPY_FLASHFREQ_40M','SPIRAM_SPEED_40M','SPIRAM_MEMTEST','SPIRAM_MODE_OCT','BOOTLOADER_WDT_ENABLE']:
    assert 'CONFIG_'+k+'=y' in cfg

assert 'CONFIG_ESPTOOLPY_FLASHMODE_DIO=y' not in cfg
print('PASS: QIO + octal PSRAM 40/40, memtest and WDT enabled')
def parse(path):
    end=0x9000
    parts={}
    for line in csv.reader(Path(path).read_text().splitlines(),skipinitialspace=True):
        if not line or line[0].startswith('#'):continue
        name,kind,sub,off,sz=line[:5]
        start,size=int(off,0),int(sz,0)
        assert start>=end and start%(65536 if kind=='app' else 4096)==0
        end=start+size
        assert end<=16*1024**2
        parts[name]=(start,size)
    return parts
a,b=map(parse,['partitions.csv','partitions_ota.csv'])
for k in ('nvs','phy_init','archive'):assert a[k]==b[k]
assert a['factory']==b['ota_0'] and b['ota_0'][1]==b['ota_1'][1] and b['otadata'][1]==8192
print('PASS: AP only + OTA defaults, dual slots and unchanged NVS/SPIFFS offsets')

src=''.join(p.read_text() for p in Path('main').rglob('*') if p.is_file())
for bad in ('mqtt','/api/network','wifi_mode_apsta','wifi_if_sta','esp_wifi_connect(', 'logger_sta','logger_net','netbox'):
    assert bad not in src.lower(),bad
for required in ('esp_wifi_set_mode(WIFI_MODE_AP)', '"/ping"', '"/api/ota"', '"/api/confirm"', 'BRIDGE_TCP_PORT 1502'):
    assert required in src
print('PASS: AP only, no broker or station, ping, OTA and bridge retained')

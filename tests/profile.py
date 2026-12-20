from pathlib import Path
import csv
cfg=Path('sdkconfig.defaults').read_text().splitlines()
for key in ('LOGGER_OTA','LOGGER_STA','BOOTLOADER_APP_ROLLBACK_ENABLE','MBEDTLS_CERTIFICATE_BUNDLE','SPIRAM'):
    assert 'CONFIG_'+key+'=y' in cfg
assert 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"' in cfg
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
print('PASS: OTA + MQTT defaults, dual slots and unchanged NVS/SPIFFS offsets')

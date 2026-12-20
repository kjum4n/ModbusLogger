from playwright.sync_api import sync_playwright
from pathlib import Path
import shutil,urllib.parse as url
html=(Path(__file__).resolve().parents[1]/'web/index.html').read_text()
csv=bytearray(('\ufefftimestamp;slave;address;id;value;unit;status;fc\n'+'2026-12-20 01:00:00.100;1;28672;Частота;50;Гц;GOOD;3\n'+'2026-12-20 01:00:00.200;1;28672;Частота;;Гц;TIMEOUT;3\n').encode())
calls=[]
def api(route):
    u=url.urlsplit(route.request.url)
    if u.path=='/':return route.fulfill(content_type='text/html; charset=utf-8',body=html)
    if u.path.endswith('/files'):return route.fulfill(json=[dict(name='modbus_20261220_010000_000.csv',size=len(csv))])
    if u.path.endswith('/download'):
        args=url.parse_qs(u.query);start=int(args['offset'][0]);calls.append(start)
        return route.fulfill(body=bytes(csv[start:start+int(args['limit'][0])]))
    if u.path.endswith('/live'):return route.fulfill(json=dict(values=[],enabled=False,mounted=True,transport='CONNECTED'))
    if u.path.endswith('/settings') and route.request.method=='POST':calls.append(route.request.post_data_json)
    return route.fulfill(json=dict(hits=[],files=[],values=[],entries=[],transport='CONNECTED',mode='logger'))
with sync_playwright() as p:
 b=p.chromium.launch(args=['--no-sandbox'])
 for width in (420,1360):
    t=b.new_page(viewport={'width':width,'height':840})
    errors=[];t.on('pageerror',lambda e:errors.append(str(e)))
    t.route('**/*',api);t.goto('http://logger.local/');t.wait_for_timeout(300)
    print('errors',errors,t.evaluate('document.body.innerText.slice(-180)'))
    t.evaluate("page('charts')");t.wait_for_timeout(350)
    print(t.locator('#chartInfo').inner_text(),errors)
    assert t.evaluate("chartSeries.size===1 && Number.isNaN([...chartSeries.values()][0][1][1])")
    before=len(csv)
    csv.extend('2026-12-20 01:00:01.350;1;28672;Частота;51;Гц;GOOD;3\n'.encode())
    t.evaluate('updateChartFromCsv()')
    assert calls[-1]==before and t.evaluate('chartEnd-chartStart')==1250
    t.evaluate("cursors=[chartStart,chartEnd];drawChart()")
    assert 'ΔY 1' in t.locator('#stats').inner_text()
    t.evaluate("page('archive');$('groupReads').checked=true;$('logMs').value=100")
    t.evaluate("persist()")
    assert calls[-1]['groupReads'] and calls[-1]['logMs']==100
    assert not errors,errors
    t.close()
 b.close()

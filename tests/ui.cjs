const fs=require('fs'),vm=require('vm'),assert=require('assert');
const html=fs.readFileSync(__dirname+'/../web/index.html','utf8');
const js=html.split('<script>')[1].split('</script>')[0];
const ids=new Map([...html.matchAll(/\bid="([^"]+)"/g)].map(m=>[m[1],null]));
const canvas=new Proxy({},{get(){return ()=>{}}});
for(const id of ids.keys())ids.set(id,{id,setAttribute(){},style:{},dataset:{},value:'',classList:{contains(){return false},add(){},remove(){},toggle(){}},getContext(){return canvas},addEventListener(){},querySelectorAll(){return []}});
const file='modbus_20261220_010000_000.csv',prefix='2026-12-20 01:00:';
let csv=Buffer.from('timestamp;slave;address;id;value;unit;status;fc\n'+prefix+'00.100;1;28672;Частота;50;Гц;GOOD;3\n'+prefix+'00.200;1;28672;Частота;;Гц;TIMEOUT;3\n');
let calls=[],saved,hw;
async function fetch(url,options){
 if(url==='/api/serial-hw'){
  if(options?.body)hw=JSON.parse(options.body);
  return {ok:true,json:()=>hw||({enabled:1,tx:17,rx:18,de:16})};
 }
 if(url.includes('/files'))return {ok:true,json:()=>[{name:file,size:csv.length}]};
 if(url.includes('/download')){
 const u=new URL(url,'http://localhost');const off=+u.searchParams.get('offset');calls.push(off);
 return {ok:true,arrayBuffer:()=>csv.subarray(off,off+Number(u.searchParams.get('limit')))};
 }
 if(url.includes('/settings')&&options?.body)saved=JSON.parse(options.body);
 return {ok:true,json:()=>({values:[],hits:[],entries:[],transport:'CONNECTED'})};
}
const ctx=vm.createContext({console,Blob,confirm:()=>true,document:{body:{classList:{remove(){}}},querySelector(){return null},addEventListener(){},getElementById:id=>ids.get(id),querySelectorAll:()=>[]},window:{addEventListener(){}},setInterval(){},setTimeout(){},localStorage:{getItem(){return null},setItem(){}},structuredClone,TextDecoder,fetch,assert});
const run=s=>vm.runInContext(s,ctx,{filename:'ui.js'});
(async()=>{
 run(js.slice(0,js.lastIndexOf('(async()=>')));
 await run('refreshChartFiles()');
 assert(run("chartSeries.size===1 && Number.isNaN([...chartSeries.values()][0][1][1])"),ids.get('chartInfo').textContent);
 const before=csv.length;
 csv=Buffer.concat([csv,Buffer.from(prefix+'01.350;1;28672;Частота;51;Гц;GOOD;3\n')]);
 await run('updateChartFromCsv()');
 assert.deepStrictEqual(calls,[0,before]);assert.equal(run('chartEnd-chartStart'),1250);
 run('cursors=[chartStart,chartEnd];drawChart()');assert.match(ids.get('stats').textContent,/ΔY 1/);
 run("scanHits=[{slave:1,function:3,address:28672,raw:1}];saveScan();scanHits[0].raw=2;diffScan()");
 assert.match(ids.get('changes').textContent,/1 → 2/);
 run('render()');
 run("$('groupReads').checked=true;$('logMs').value='100';$('retries').value='0'");
 for(const el of ids.values())el.value=String(el.value);
 await run("persist()");
 assert(saved?.groupReads&&saved.logMs===100);
 run("$('scope').checked=true;switchSource();scopeUpdate({enabled:true,values:[{fc:3,slave:1,address:28672,ageMs:1,ok:true,name:'Гц',value:50}]})");
 assert.equal(run("chartSeries.get('1:28672:3')[0][1]"),50);
 run("$('hwPanel').open=true");await run("readSerialHw()");
 assert(ids.get('hwSource').value==='1'&&!ids.get('hwTx').disabled);
 run("$('hwSource').value='1';$('hwTx').value=16");await run("saveSerialHw()");assert(!hw);
 run("$('hwTx').value=17");await run("saveSerialHw()");
 assert(hw.enabled===1&&hw.tx===17&&hw.rx===18&&hw.de===16);
 run("$('hwTx').value=16;$('hwSource').value='0';showSerialPins()");await run("saveSerialHw()");
 assert(hw.enabled===0&&hw.tx===17&&ids.get('hwTx').disabled);
 await run("readSerialHw()");assert(ids.get('hwSource').value==='0');
 run("$('hwSource').value='1';showSerialPins()");await run("saveSerialHw()");
 assert(hw.enabled===1&&!ids.get('hwTx').disabled);
 console.log('UI mock PASS' ,calls);
})().catch(e=>{console.error(e);process.exitCode=1});

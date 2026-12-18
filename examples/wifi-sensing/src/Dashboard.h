#pragma once
static const char dashboard[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Channel monitor</title>
<style>
:root{color-scheme:dark;--ink:#e8f0f4;--dim:#9cabb9;--line:#2a3642;--a:#59e3c3;--b:#ffbd73}
*{box-sizing:border-box}body{background:#0c1118;color:var(--ink);margin:0;font:15px/1.5 system-ui,sans-serif;font-variant-numeric:tabular-nums}
main{max-width:1040px;margin:auto;padding:22px 22px 42px}
header,nav,.row,.legend,.buttons,footer{display:flex;align-items:center;gap:16px;flex-wrap:wrap}
header,.row,footer{justify-content:space-between}header{padding-bottom:18px;border-bottom:1px solid var(--line)}
h1,h2,p{margin:0}h1{font-size:21px;letter-spacing:-.6px}h2{font-size:16px;letter-spacing:-.25px}
svg{vertical-align:-4px;margin-right:10px}a{color:var(--a);text-decoration:none}a:hover{text-decoration:underline}
nav,small,.dim,.legend,footer{font-size:13px;color:var(--dim)}
section{background:#131b25;border:1px solid var(--line);border-radius:14px;padding:18px 20px;margin-bottom:16px}
.hero{padding:23px 0 21px}.eyebrow{font-size:11px;letter-spacing:1.6px;text-transform:uppercase;color:var(--dim);font-weight:650}
#state{font-size:clamp(28px,5vw,44px);line-height:1.25;letter-spacing:-1.3px;font-weight:600}
#state:first-letter{text-transform:uppercase}#state[data-mode=motion]{color:var(--b)}#state[data-mode=quiet]{color:var(--a)}
#guide{max-width:450px;color:var(--dim);font-size:14px}
.stats{display:grid;grid-template-columns:repeat(4,1fr);gap:12px;border-top:1px solid var(--line);margin:16px 0 10px;padding-top:15px}
.metric{font-size:25px;letter-spacing:-.7px;font-weight:550}#level{color:var(--a)}
.legend span:before{content:"";display:inline-block;width:15px;height:2px;background:var(--a);margin:0 6px 4px 0}
.legend span+span:before{background:var(--b)}canvas{width:100%;height:190px;display:block;margin:14px 0 6px}
#profile{height:160px}#heat{height:96px;margin-top:6px}.scale{display:inline-block;vertical-align:middle;width:60px;height:7px;border-radius:2px;background:linear-gradient(to right,#59e3c3,#263949,#ffbd73)}.tool{border-top:1px solid var(--line);margin-top:14px;padding-top:15px;gap:12px}
button,select{border:1px solid #415065;background:#1b2836;padding:9px 13px;border-radius:8px;color:var(--ink);font:inherit;font-size:13px;font-weight:550;cursor:pointer}
button:hover,select:hover{border-color:var(--a)}button:disabled{opacity:.5;cursor:default}
button[aria-pressed=true],#learn{color:var(--a);border-color:#347968;background:#14322e}
#record[aria-pressed=true]{color:var(--b);border-color:var(--b);background:#312516}
.buttons{gap:6px}#message{color:var(--b)}#capture{color:var(--dim);font-size:13px}
footer{padding:0 2px}.diag{display:grid;grid-template-columns:repeat(3,1fr);gap:12px;margin:14px 0 0}
dt{color:var(--dim);font-size:12px}dd{margin:1px 0;font:14px/1.6 ui-monospace,monospace}
summary{cursor:pointer}details p{color:var(--dim);font-size:14px;margin:10px 0}
[hidden]{display:none!important}
@media(max-width:640px){main{padding:16px 12px}section{padding:15px 13px}.stats,.diag{grid-template-columns:repeat(2,1fr)}
header,.row,.legend{gap:10px}.hero{padding:16px 3px}.metric{font-size:22px}nav{gap:12px}canvas{height:166px}#profile{height:145px}#guide{width:100%}h1{font-size:19px}}
</style></head>
<body><main>
<header><h1><svg width="26" height="22" viewBox="0 0 26 22" aria-hidden="true"><path stroke="#59e3c3" fill="none" stroke-width="2.5" stroke-linecap="round" d="M2 9v4m5-8v12m6-15v18m6-14v10m5-7v4"/></svg>Channel monitor</h1>
<nav><a id="history" hidden>History</a><a id="system">ESP System</a></nav></header>
<div class="hero row"><div><div id="name" class="eyebrow">XIAO ESP32C6</div><div id="state" role="status">Connecting…</div></div>
<p id="guide">Looking for the local sensor.</p></div>
<div id="rx" hidden>
<section>
<div class="row"><h2>Motion over 45 seconds</h2><div class="legend"><span>Energy</span><span>Trigger</span></div></div>
<div class="stats">
<div><small>Motion energy</small><div id="level" class="metric">—</div></div>
<div><small>Shift from quiet</small><div id="drift" class="metric">—</div></div>
<div><small>Signal strength</small><div id="rssi" class="metric">—</div></div>
<div><small>Usable CSI / 1 s</small><div id="frames" class="metric">—</div></div>
</div>
<canvas id="time" aria-label="Recent normalized CSI variation and trigger, percent"></canvas>
<div id="heatBlock" hidden>
<div class="row"><small>Change from quiet by bin</small><small>−25% <span class="scale"></span> +25%</small></div>
<canvas id="heat" aria-label="Channel shape relative to quiet over the same 45 seconds, one row per bin"></canvas>
</div>
<div class="row tool">
<div class="buttons"><button id="learn">Learn quiet</button><label class="dim" for="threshold">Margin</label>
<select id="threshold"><option>0.25</option><option>0.5</option><option>0.75</option><option selected>1</option><option>1.5</option><option>2</option><option>3</option><option>4</option></select>×</div>
<small id="noise"></small></div><p id="message" role="status"></p></section>
<section>
<div class="row"><h2>Channel response</h2><div class="buttons"><button id="shape" aria-pressed="true">Amplitude</button><button id="raw" aria-pressed="false">Raw I/Q</button></div></div>
<div class="row" style="margin-top:12px"><div class="legend"><span id="first">Current</span><span id="second">Quiet</span></div><small id="profileNote"></small></div>
<canvas id="profile" aria-label="Current and quiet channel response or signed real and imaginary CSI pairs"></canvas>
<div class="row tool"><div class="buttons"><button id="record" aria-pressed="false">Record raw CSV</button><a id="save" hidden>Save CSV</a></div>
<span id="capture">Up to 60 s at the receive rate</span></div>
</section>
</div>
<section><h2>Radio diagnostics</h2><dl id="diag" class="diag"></dl></section>
<section id="help" hidden><details><summary>How to read a crossing</summary>
<p>Stand clear and press Learn quiet. After about 9 seconds, cross between the boards, stop and then walk back. Motion energy measures how much the normalized channel shape varies within a second. The amber line is the trigger. Lower the margin to pick up smaller changes.</p>
<p>Shift compares the current one-second average with the learned shape. A high shift can persist after movement stops. A chair or a door can cause it too. Moving the boards calls for a new baseline.</p>
<p>The coloured strip uses the same time axis. Each row is a bin, with teal below its quiet amplitude and amber above, as a fraction of the packet RMS. Each column is a browser snapshot. Look for changes that span several bins and persist when energy falls.</p>
<p>Each raw point is a signed complex pair in driver order. The graph hides a flagged first word. CSV keeps the original bytes and flag. Capture IDs reveal browser gaps, while queue drops and sequence gaps are counted separately. Keep this tab visible while recording.</p>
<p>History retains about 20 minutes of five-second summaries in RAM. Recalibration and margin changes are temporary.</p>
</details></section>
<footer><span id="link">Local Wi-Fi</span><span>ESP-NOW · HT20</span></footer>
</main>
<script>
'use strict';
const $=id=>document.getElementById(id),sys='http://'+location.hostname+':8080';
$('system').href=sys+'/';$('history').href=sys+'/telemetry?series=csi.peak&limit=120';
const fmt=(n,unit='',digits=1)=>Number.isFinite(n)?n.toFixed(digits)+unit:'—';
const hints={
  'no probes':'Power the second board. Hold BOOT on that board for 2 seconds and release to switch it to TX.',
  'no CSI':'Probes are arriving without usable CSI. Check the reported length, rejected frames and queue drops.',
  'sparse CSI':'Waiting for 30 usable frames in the last second. Check link quality if this persists.',
  quiet:'Cross the link, pause for two seconds, then return. Watch energy and shift separately.',
  motion:'The channel is changing. Stand still to see whether the shift from quiet persists.',
  transmitting:'Join the receiver’s CSI-RX network to see motion. The send rate measures local submissions.'
};
let latest,raw=false,trace=[],recording=null,fileURL,changing=false;
function plot(id,series,low,high,left,right,split=-1){
  const element=$(id),w=element.clientWidth,h=element.clientHeight,d=Math.min(2,devicePixelRatio||1);
  if(!w||!h)return;
  element.width=w*d;element.height=h*d;
  const c=element.getContext('2d');c.scale(d,d);c.font='11px system-ui';
  const x=t=>36+(w-45)*t, y=v=>10+(h-35)*(high-v)/(high-low);
  c.fillStyle='#99adbe';c.strokeStyle='#2a3642';c.textAlign='right';
  for(let i=0;i<=4;i++){
    const v=low+(high-low)*i/4;
    c.fillText(+(v.toFixed(high-low>20?0:2)),29,y(v)+4);
    c.beginPath();c.moveTo(x(0),y(v));c.lineTo(x(1),y(v));c.stroke();
  }
  c.fillText(right,x(1),h-4);c.textAlign='left';c.fillText(left,x(0),h-4);
  series.forEach((points,i)=>{
    c.strokeStyle=i?'#ffbd73':'#59e3c3';c.lineWidth=i?1.5:2;
    c.setLineDash(i && (!raw || id==='time') ? [5,4] : []);c.beginPath();
    let prev=-2;
    points.forEach(([t,v],j)=>{
      if(!Number.isFinite(v)){prev=-2;return}
      if(prev<0||j===split||(id==='time'&&t-prev>0.018))c.moveTo(x(t),y(v));else c.lineTo(x(t),y(v));
      prev=t;
    });c.stroke();
  });
}
function heat(d){
  $('heatBlock').hidden=!d.reference;
  if(!d.reference)return;
  const canvas=$('heat'),w=canvas.clientWidth,h=canvas.clientHeight;
  if(!w||!h)return;
  const scale=Math.min(2,devicePixelRatio||1);
  canvas.width=w*scale;canvas.height=h*scale;
  const c=canvas.getContext('2d');c.scale(scale,scale);
  c.fillStyle='#0c131d';c.fillRect(36,0,w-45,h);
  c.fillStyle='#99adbe';c.font='11px system-ui';c.textAlign='right';
  c.fillText('5',29,10);c.fillText('26',29,h/2-2);c.fillText('37',29,h/2+11);c.fillText('58',29,h-2);
  for(const p of trace){
    if(!p.change)continue;
    const x=w-9-(w-45)*(((d.ms-p.ms)>>>0)+200)/45000;
    for(let i=0;i<44;++i){
      const v=p.change[i],a=Math.min(1,Math.abs(v)*4);
      c.fillStyle='#263949';c.fillRect(x,i*h/44,(w-45)/225+0.3,h/44+0.3);
      c.fillStyle=v<0?'#59e3c3':'#ffbd73';c.globalAlpha=a;
      c.fillRect(x,i*h/44,(w-45)/225+0.3,h/44+0.3);c.globalAlpha=1;
    }
  }
  c.fillStyle='#131b25';c.fillRect(36,h/2-1,w-45,2);
}
function draw(){
  const d=latest;if(!d||d.role!=='rx')return;
  heat(d);
  const top=Math.max(3,...trace.map(p=>Math.max(p.level||0,p.trigger||0)));
  plot('time',['level','trigger'].map(k=>trace.map(p=>[1-((d.ms-p.ms)>>>0)/45000,p[k]])),0,Math.ceil(top*1.2),'−45 s','Now');
  $('shape').setAttribute('aria-pressed',!raw);$('raw').setAttribute('aria-pressed',raw);
  $('first').textContent=raw?'I · real':'Current';$('second').textContent=raw?'Q · imaginary':'Quiet';
  const points=a=>(a||[]).map((v,i)=>[i/(a.length-1),v]);
  if(raw){
    const iq=d.iq||[],n=iq.length/2;
    const parts=[1,0].map(k=>points(Array.from({length:n},(_,i)=>d.firstInvalid&&i<2?null:iq[2*i+k])));
    plot('profile',parts,-128,128,'Pair 0',n?'Pair '+(n-1):'');
    $('profileNote').textContent=n?'Last capture · '+d.age+' ms ago':'Waiting for CSI';
  }else{
    const max=Math.max(2,...(d.shape||[]),...(d.reference||[]));
    plot('profile',[points(d.shape),points(d.reference)],0,Math.ceil(max*2)/2,'Bins 5–26','Bins 37–58',22);
    $('profileNote').textContent='44 bins · normalized RMS';
  }
}
function render(d){
  if(latest&&latest.boot!==d.boot){trace=[];if(recording)finish('Board restarted')}
  if(d.role==='rx'&&(!trace.length||trace.at(-1).ms!==d.ms))
    trace.push({ms:d.ms,level:d.level,trigger:d.trigger,
      change:d.shape&&d.reference?d.shape.map((v,i)=>v-d.reference[i]):null});
  trace=trace.filter(p=>((d.ms-p.ms)>>>0)<=45000);
  latest=d;
  const rx=d.role==='rx',state=d.error?'radio error':rx?d.state:'transmitting';
  for(const id of ['rx','history','help'])$(id).hidden=!rx;
  $('name').textContent=d.name+'  /  '+(rx?'Receiver':'Transmitter');
  $('state').textContent=state;$('state').dataset.mode=state;
  $('guide').textContent=d.error||(state==='learning'?'Keep the link still. Learning quiet · '+Math.round(d.learn/d.steps*100)+'%':hints[state]);
  $('link').textContent='Channel '+d.channel+' · '+d.target+' Hz target · '+Math.round(d.heap/1024)+' KiB free';
  const rows=rx?[
    ['ESP-NOW probes',fmt(d.hz,' Hz')],['Sequence gaps',d.missing],['CSI callbacks',d.csi],
    ['Last CSI length',fmt(d.length,' B',0)],['Rejected frames',d.bad],['Queue drops',d.dropped],
    ['RSSI deviation',fmt(d.jitter,' dB',2)],['Probe age',fmt(d.probeAge,' ms',0)],['Transmitter',d.peer||'Searching']
  ]:[['Submitted',d.packets],['Submit rate',fmt(d.hz,' Hz')],['Send errors',d.errors],['Station MAC',d.mac]];
  $('diag').replaceChildren(...rows.map(([k,v])=>{
    const box=document.createElement('div'),dt=document.createElement('dt'),dd=document.createElement('dd');
    dt.textContent=k;dd.textContent=v;box.append(dt,dd);return box;
  }));
  if(!rx)return;
  $('level').textContent=fmt(d.level,'%',2);$('drift').textContent=fmt(d.drift,'%',2);
  $('rssi').textContent=fmt(d.rssi,' dBm');$('frames').textContent=d.count+' / '+d.target;
  $('noise').textContent='Floor '+fmt(d.floor,'%',2)+' · Trigger '+fmt(d.trigger,'%',2);
  if(!changing&&document.activeElement!==$('threshold'))$('threshold').value=d.multiplier;
  $('record').disabled=!recording&&(!d.frame||d.age>500);
  draw();
}
async function get(url,options={}){
  const controller=new AbortController(),timer=setTimeout(()=>controller.abort(),2500);
  try{
    const res=await fetch(url,{cache:'no-store',signal:controller.signal,...options});
    const text=await res.text();if(!res.ok)throw Error(text||res.status);return text;
  }finally{clearTimeout(timer)}
}
async function control(action){
  changing=true;$('message').textContent='';
  try{
    await get('/api/control',{method:'POST',headers:{'X-CSI-Control':'1'},body:new URLSearchParams({action,value:$('threshold').value})});
    if(action==='learn')trace=[];
  }catch(e){$('message').textContent='Control failed. '+e.message}
  finally{changing=false}
}
$('learn').onclick=()=>control('learn');$('threshold').onchange=()=>control('threshold');
$('raw').onclick=()=>{raw=true;draw()};$('shape').onclick=()=>{raw=false;draw()};
window.onresize=draw;
function finish(note=''){
  const r=recording;recording=null;
  $('record').textContent='Record raw CSV';$('record').setAttribute('aria-pressed','false');
  $('capture').textContent=[note,r.count+' frames',r.gaps+' skipped'].filter(Boolean).join(' · ');
  if(!r.count)return;
  fileURL=URL.createObjectURL(new Blob(r.parts,{type:'text/csv'}));
  const a=$('save');a.href=fileURL;a.download='csi-'+r.boot+'-'+r.start+'.csv';a.hidden=false;
}
$('record').onclick=()=>{
  if(recording){finish();return}
  if(fileURL)URL.revokeObjectURL(fileURL);
  $('save').hidden=true;
  recording={boot:latest.boot,last:latest.frame,start:Date.now(),parts:[],gaps:0,count:0};
  $('record').textContent='Stop capture';$('record').setAttribute('aria-pressed','true');$('capture').textContent='Recording…';
};
async function readRaw(r){
  const data=await get('/api/raw.csv?after='+r.last);
  if(recording!==r)return;
  const [header,...lines]=data.trim().split('\n');
  if(!r.parts.length)r.parts.push(header+'\n');
  for(const line of lines){
    const [id,boot]=line.split(',',2).map(Number);
    if(boot!==r.boot){finish('Board restarted');return}
    r.gaps+=id-r.last-1;r.last=id;r.count++;
  }
  if(lines.length)r.parts.push(lines.join('\n')+'\n');
  const sec=Math.floor((Date.now()-r.start)/1000);
  $('capture').textContent=sec+' s · '+r.count+' frames · '+r.gaps+' skipped';
  if(sec>=60)finish();
}
async function poll(){
  const start=Date.now();
  try{
    render(JSON.parse(await get('/api/live')));
    if(recording)await readRaw(recording);
  }catch(e){
    $('state').textContent='Connection lost';$('state').dataset.mode='';
    $('guide').textContent='Showing the last reading. Reconnecting to the board…';
    if(recording)finish('Interrupted');
  }
  setTimeout(poll,Math.max(25,200-(Date.now()-start)));
}
poll();
</script></body></html>)HTML";

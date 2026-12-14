#pragma once

#include <Arduino.h>

namespace EspSystem {

// Kept in program flash. The page talks only to the stable /api/telemetry
// endpoints and does not know which storage backend implements them.
static const char kTelemetryPage[] PROGMEM = R"HTML(
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP System telemetry</title>
<style>
:root{font-family:system-ui,-apple-system,sans-serif;color-scheme:light;background:#fff;color:#18222b}
body{max-width:1120px;margin:28px auto;padding:0 18px;line-height:1.45}
h1{font-size:1.55rem;font-weight:600;margin:0 0 5px}
small,.muted{opacity:.72}
.toolbar{display:flex;flex-wrap:wrap;gap:10px;align-items:end;margin:22px 0 14px}
label{display:flex;flex-direction:column;gap:4px;font-size:.85rem}
select,button,a.button{font:inherit;padding:7px 10px;border:1px solid #888;background:transparent;color:inherit;text-decoration:none}
button:disabled{opacity:.4}
#summary{font-size:.85rem;margin:8px 0 14px;opacity:.8}
#chart-wrap{border:1px solid #888;padding:10px 8px 4px}
canvas{display:block;width:100%;height:310px}
#message{min-height:1.4em;font-size:.88rem;margin:8px 0}
#diagnostics{border-top:1px solid #888;margin-top:14px;padding-top:10px;font-size:.84rem}
#diagnostics h2{font-size:1rem;font-weight:600;margin:0 0 5px}
#diagnostic-status{font-weight:600}
#diagnostic-metrics{opacity:.76;margin-top:4px;line-height:1.55}
code{font-family:ui-monospace,SFMono-Regular,monospace}
.actions{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
body.compact{margin:8px auto;padding:0 8px}
body.compact h1,body.compact #summary,body.compact #diagnostics,body.compact #system-status,body.compact #exports,body.compact #save,body.compact #defaults{display:none}
@media(max-width:620px){body{margin:14px auto}.toolbar{align-items:stretch}.toolbar label{flex:1 1 140px}canvas{height:230px}}
#compare label,.plot-tools,.plot-tools label{display:inline-flex;align-items:center;gap:.4em;flex-direction:row}
#compare label{margin-right:1em}.plot-tools{margin:.5em 0;flex-wrap:wrap}#point{min-height:1.5em}
#series{display:flex;flex-wrap:wrap;gap:6px;width:100%}#series button[aria-pressed=true]{background:var(--trace);color:white}#exports a{margin-right:8px}
</style>
</head>
<body>
<header>
  <h1>Telemetry</h1>
  <div class="muted"><small><a target="_top" href="/">ESP System console</a> / Telemetry</small></div>
</header>
<details id="system-status"><summary>System status</summary>
  <p><a href="/api/system" target="_blank" rel="noopener">Open system JSON</a></p>
  <pre id="system-json" style="white-space:pre-wrap"></pre>
</details>
<div class="toolbar">
  <div id="series" role="group" aria-label="Telemetry series"></div>
  <label>Batch size
    <select id="limit" aria-label="Batch size">
      <option value="100">100</option>
      <option value="250" selected>250</option>
      <option value="500">500</option>
    </select>
  </label>
  <div class="actions">
    <button id="refresh" type="button">Refresh</button>
    <button id="newest" type="button">Newest</button>
    <button id="older" type="button" disabled>Load older</button>
    <button id="save">Save defaults here</button><button id="defaults">Use device defaults</button>
    <span id="exports"></span>
  </div>
</div>
<div id="summary" aria-live="polite"></div>
<section id="diagnostics" aria-live="polite">
  <h2>Store reader diagnostics</h2>
  <div id="diagnostic-status">Diagnostics will appear after the first query.</div>
  <div id="diagnostic-metrics" class="muted"></div>
</section>
<details id="sql-panel" hidden>
  <summary>SQL reports</summary>
  <label>Read-only query<select id="sql"></select></label>
  <button id="run-sql" type="button">Run query</button>
  <pre id="sql-result" style="overflow:auto" aria-live="polite"></pre>
</details>
<div id="chart-wrap"><canvas id="chart" aria-label="Selected telemetry series chart"></canvas></div>
<div class="plot-tools">
  <button id="zoom-in">+</button><button id="zoom-out">−</button><button id="reset-view">Reset view</button>
</div>
<small>Shading shows min–max around the mean. Zoom in for raw detail where available. Zoom out at the edge to load older data. The vertical labels follow the last active series you selected. Hover or tap a point to inspect it.</small>
<div id="point" role="status"></div>
<details><summary>Statistics for visible horizontal range</summary><div id="stats"></div></details>
<p id="events-link"><a href="/api/system/events" target="_blank" rel="noopener">System event log</a></p>
<div id="message" role="status"></div>
<details><summary>Query recorded data</summary>
<form id="query" class="toolbar">
<label>Series<select id="query-series"></select></label>
<label>Before record ID<input id="before" inputmode="numeric" pattern="[1-9][0-9]*"></label>
<label>Records<input id="size" type="number" min="1" max="500" required value="20"></label>
<button>Query</button><a id="query-link" target="_blank" rel="noopener"></a>
</form><pre id="result" style="overflow:auto;max-height:24em"></pre></details>
<script>
(() => {
  const el = id => document.getElementById(id);
  const params = new URLSearchParams(location.search);
  let descriptors = [];
  const pages = new Map(), preference = 'esp.telemetry.defaults';
  let revision=0, pending, loading=false, backend='', automatic=true;
  const selected = new Set();
  const color = d => 'hsl('+((descriptors.indexOf(d)*137+197)%360)+' 66% 32%)';
  const number = (n,d) => d.precision >= 0 ? Number(n).toFixed(d.precision) : String(Number(Number(n).toPrecision(6)));

  if (params.get('compact') === '1') document.body.classList.add('compact');
  const requestedLimit = Number(params.get('limit'));
  if ([100,250,500].includes(requestedLimit)) el('limit').value = String(requestedLimit);

  function displayTime(row) {
    if (row.utc_ms !== null && row.utc_ms !== undefined) {
      const date = new Date(Number(row.utc_ms));
      return Number.isNaN(date.getTime()) ? String(row.utc_ms) : date.toISOString();
    }
    if (Number(row.boot_id)) return 'boot ' + row.boot_id + ' / ' + row.monotonic_ms + ' ms';
    return 'time unavailable';
  }

  function qualityText(flags) {
    const names = [];
    if (flags & 1) names.push('invalid');
    if (flags & 2) names.push('suspect');
    if (flags & 4) names.push('stale');
    if (flags & 8) names.push('estimated');
    if (flags & 16) names.push('saturated');
    if (flags & 32) names.push('sensor fault');
    if (flags & 64) names.push('time uncertain');
    return names.length ? names.join(', ') : 'good';
  }

  function valueText(row, descriptor) {
    if (row.value === null || row.value === undefined) return '—';
    const value = row.value;
    if (descriptor && descriptor.value_type === 3) return value ? 'on' : 'off';
    return (typeof value === 'number' ? number(value,descriptor) : String(value)) + (descriptor && descriptor.unit ? ' ' + descriptor.unit : '');
  }

  function chartValue(row) {
    if (typeof row.value === 'boolean') return row.value ? 1 : 0;
    if (typeof row.value === 'number' && Number.isFinite(row.value)) return row.value;
    return null;
  }

  const chart = el('chart');
  let view, bounds, hits=[], plot, boot, axis, traces=[];
  function domain(values,pad){
    if (!values.length) return [0,1];
    let lo=Infinity, hi=-Infinity;
    for(const value of values){lo=Math.min(lo,value);hi=Math.max(hi,value);}
    const margin=lo===hi ? pad : (hi-lo)*0.035;
    return [lo-margin,hi+margin];
  }
  const xOf = r => boot == null ? r.utc_ms : r.boot_id===boot ? r.monotonic_ms : null;
  const valid = r => chartValue(r)!==null && !(r.quality_flags & 1);
  function chartData(){
    traces=[...selected].map(d=>({d,rows:(pages.get(d)?.samples || []).slice().reverse()}));
    const all=traces.flatMap(t=>t.rows);
    boot=all.some(r=>r.utc_ms!=null) ? null : all.at(-1)?.boot_id;
    const xs=all.filter(r=>xOf(r)!=null).flatMap(r=>[xOf(r),r.end ?? xOf(r)]);
    bounds=domain(xs,1000);if(automatic || !view)view=bounds.slice();
    const omitted=all.filter(r=>xOf(r)==null).length;
    el('message').textContent=!selected.size ? 'Select a series.' : !xs.length ?
      'No samples in this page.' :
      omitted ? omitted+' samples without a comparable timestamp omitted from the plot.' : '';
    drawChart();
    const summaries=all.filter(r=>r.count);
    const represented=summaries.reduce((n,r)=>n+r.count,0);
    el('summary').textContent=backend+' · '+(all.length-summaries.length)+' raw readings loaded · '+
      summaries.length+' stored summaries covering '+represented+' readings'+(loading?' · loading…':'');
  }

  // At low magnification, group adjacent raw gauge readings for display only.
  function displayRows(rows,d){
    if(!d.range_seconds || boot!=null || view[1]-view[0]<86400000)return rows;
    const width=d.range_seconds*1000, groups=[];
    let group;
    for(const r of rows){
      if(r.count || !valid(r) || r.utc_ms==null){
        groups.push(r);group=null;continue;
      }
      const bucket=Math.floor(r.utc_ms/width);
      if(!group || group.bucket!==bucket || group.boot_id!==r.boot_id || group.quality_flags!==r.quality_flags){
        const value=chartValue(r);
        group={...r,bucket,value,end:r.utc_ms,displayOnly:true,count:1,low:value,high:value};
        groups.push(group);
      }else{
        group.end=r.utc_ms;
        group.low=Math.min(group.low,r.value);group.high=Math.max(group.high,r.value);
        group.value+=(r.value-group.value)/++group.count;
      }
    }
    return groups;
  }
  function reading(r,d){
    if(!r.count) return valueText(r,d);
    if(d.value_type===3)return (r.displayOnly?'Display bucket':'Stored summary')+' · '+(100*r.value).toFixed(1)+'% sampled on (n='+r.count+')';
    return (r.displayOnly?'Display bucket · ':'Stored summary · ')+number(r.low,d)+'–'+number(r.high,d)+' '+d.unit+' (mean '+number(r.value,d)+', n='+r.count+')';
  }
  function drawChart(){
    if(!view) return;
    const {width:w,height:h}=chart.getBoundingClientRect(),ratio=window.devicePixelRatio||1;
    chart.width=Math.round(w*ratio);chart.height=Math.round(h*ratio);
    const ctx=chart.getContext('2d');ctx.scale(ratio,ratio);
    const L=74,R=w-12,T=25,B=h-32;plot={L,R};hits=[];el('point').textContent='';
    if(R<=L || B<=T) return;
    ctx.fillStyle='#fff';ctx.fillRect(0,0,w,h);ctx.font='12px system-ui';
    const scales=new Map(), px=x=>L+(x-view[0])/(view[1]-view[0])*(R-L);
    for(const {d,rows} of traces){
      if(!scales.has(d.unit)) scales.set(d.unit,[]);
      for(const r of rows) if(xOf(r)!=null && valid(r)) scales.get(d.unit).push(r.low??chartValue(r),r.high??chartValue(r));
    }
    for(const [unit,values] of scales) scales.set(unit,domain(values,1));
    for(const {d} of traces)if(d.value_type===3)scales.set(d.unit,[0,1]);
    if(axis && scales.has(axis.unit)){
      const [lo,hi]=scales.get(axis.unit);
      ctx.fillStyle=color(axis);ctx.fillText(axis.unit||'Value',6,15);ctx.textAlign='right';
      for(let i=0;i<=4;i++){
        const y=B-(B-T)*i/4;ctx.fillText(axis.value_type===3?i*25+'%':number(lo+(hi-lo)*i/4,axis),L-6,y+4);
        ctx.strokeStyle='#dae1e6';ctx.beginPath();ctx.moveTo(L,y);ctx.lineTo(R,y);ctx.stroke();
      }
    }
    const label=x=>boot==null ? new Date(x).toLocaleString() : 'Boot '+boot+' · '+Math.round(x/1000)+' s';
    ctx.fillStyle='#344556';ctx.textAlign='left';ctx.fillText(label(view[0]),L,B+20);
    ctx.textAlign='right';ctx.fillText(label(view[1]),R,B+20);
    ctx.save();ctx.beginPath();ctx.rect(L,T,R-L,B-T);ctx.clip();
    el('stats').replaceChildren();
    for(const {d,rows} of traces){
      const [lo,hi]=scales.get(d.unit),py=y=>B-(y-lo)/(hi-lo)*(B-T);
      ctx.fillStyle=color(d);ctx.strokeStyle=color(d);ctx.lineWidth=2;
      let last=null,n=0,sum=0,min=Infinity,max=-Infinity;
      for(const r of displayRows(rows,d)){
        const x=xOf(r);
        if(x==null || !valid(r)){last=null;continue;}
        const a=px(x),b=py(chartValue(r));
        if(r.count){
          const width=Math.max(1,px(r.end)-a);
          ctx.globalAlpha=.24;ctx.fillRect(a,py(r.high),width,Math.max(2,py(r.low)-py(r.high)));ctx.globalAlpha=1;
          ctx.fillRect(a,b,width,2);
          if(last?.count && last.boot_id===r.boot_id && last.quality_flags===r.quality_flags &&
             last.end<=x && x-last.end<=d.range_seconds*1000){
            const left=px(last.end);
            ctx.beginPath();ctx.moveTo(left,py(last.high));ctx.lineTo(a,py(r.high));
            ctx.lineTo(a,py(r.low));ctx.lineTo(left,py(last.low));ctx.closePath();
            ctx.globalAlpha=.24;ctx.fill();ctx.globalAlpha=1;
            ctx.beginPath();ctx.moveTo(left,py(last.value));ctx.lineTo(a,b);ctx.stroke();
          }
          last=r;
        }else{
          if(last && !last.count && last.boot_id===r.boot_id && xOf(last)<=x){
            ctx.beginPath();ctx.moveTo(px(xOf(last)),py(chartValue(last)));if(d.kind===1)ctx.lineTo(a,py(chartValue(last)));ctx.lineTo(a,b);ctx.stroke();
          }
          ctx.fillRect(a-2,b-2,4,4);last=r;
        }
        if((r.end??x)>=view[0] && x<=view[1]){
          const count=r.count??1;n+=count;sum+=chartValue(r)*count;
          min=Math.min(min,r.low??chartValue(r));max=Math.max(max,r.high??chartValue(r));
          hits.push({a,b,right:r.end?px(r.end):a,r,d});
        }
      }
      const entry=document.createElement('div');entry.style.color=color(d);
      entry.textContent=d.name+' · '+n+' valid'+(n?' · min '+number(min,d)+' · mean '+(d.value_type===3?(100*sum/n).toFixed(1)+'% sampled on':number(sum/n,d))+' · max '+number(max,d)+' '+d.unit:'');
      el('stats').append(entry);
    }
    ctx.restore();
  }
  function zoom(factor,anchor){
    if(!view)return;
    const full=bounds[1]-bounds[0],old=view[1]-view[0],span=Math.min(full,Math.max(1,old*factor));
    const lo=Math.max(bounds[0],Math.min(bounds[1]-span,view[0]+anchor*(old-span)));
    if(factor>1 && old>=full-1 && !loading && hasOlder()){
      loadSamples(true);return;
    }
    automatic=span===full;
    view=[lo,lo+span];drawChart();
  }
  chart.addEventListener('wheel',e=>{
    if(!plot || !selected.size || !e.deltaY)return;
    e.preventDefault();zoom(e.deltaY<0?.8:1.25,Math.max(0,Math.min(1,(e.offsetX-plot.L)/(plot.R-plot.L))));
  },{passive:false});
  el('zoom-in').onclick=()=>zoom(.8,.5);el('zoom-out').onclick=()=>zoom(1.25,.5);
  el('reset-view').onclick=()=>{if(bounds){automatic=true;view=bounds.slice();drawChart();}};
  chart.onpointermove=chart.onpointerdown=e=>{
    let nearest,dist=18;
    for(const hit of hits){
      const delta=Math.hypot(Math.max(0,hit.a-e.offsetX,e.offsetX-hit.right),e.offsetY-hit.b);
      if(delta<dist){nearest=hit;dist=delta;}
    }
    el('point').textContent=nearest ? nearest.d.name+' · '+reading(nearest.r,nearest.d)+' · '+displayTime(nearest.r)+
      (nearest.r.count?'':' · '+qualityText(nearest.r.quality_flags)) : '';
  };
  chart.onpointerleave=()=>{el('point').textContent='';};
  function renderDiagnostics(d) {
    if (!d) return;
    const status = d.last_result || 'unknown';
    const message = d.last_message || 'No provider-specific detail was supplied.';
    el('diagnostic-status').textContent = 'Last store result: ' + status + ' — ' + message;
    el('diagnostic-metrics').textContent =
      'Read operations: ' + d.read_operations +
      ' · source units found/read: ' + d.source_units_found + '/' + d.source_units_read +
      ' · records examined/rejected: ' + d.records_examined + '/' + d.records_rejected +
      ' · records returned: ' + d.records_returned +
      ' · invalid values: ' + d.invalid_values +
      ' · last series ID: ' + d.last_series_id +
      ' (cumulative since boot)';
  }

  // Retry only idempotent chart reads after a transient radio interruption.
  async function chartRequest(url,signal){
    for(let attempt=0; ; ++attempt){
      try{
        const response=await fetch(url,{cache:'no-store',signal});
        if(response.status===503 && attempt===0)throw Error('Store unavailable');
        return response;
      }catch(error){
        if(attempt || signal?.aborted)throw error;
        await new Promise(resolve=>setTimeout(resolve,1200));
      }
    }
  }
  const hasOlder=()=>[...selected].some(d=>pages.get(d)?.more);
  async function loadSamples(older=false,keep=false){
    const token=++revision;
    pending?.abort();
    pending=new AbortController();
    if(!older && !keep)pages.clear();
    for(const d of pages.keys())if(!selected.has(d))pages.delete(d);
    automatic=true;loading=true;el('older').disabled=true;
    chartData();
    const batch=Number(el('limit').value);
    const targets=[...selected].filter(d=>older ? pages.get(d)?.more : !pages.has(d));
    try{
      // Give every trace a recent slice before fetching any larger batches.
      for(const limit of older?[batch]:[32,batch]){
        for(const d of targets){
          const prior=pages.get(d);
          if(prior && !prior.more)continue;
          const query=new URLSearchParams({series_id:d.id,limit,stats:0});
          if(prior)query.set('before_id',prior.oldest_id);
          const res=await chartRequest('/api/telemetry/samples?'+query,pending.signal);
          const data=await res.json();
          if(token!==revision)return;
          if(!res.ok || data.store_result!=='ok')throw Error(data.message||data.diagnostics?.last_message||data.store_result||res.status);
          const more=data.samples.length===limit && data.oldest_id && (!prior || data.oldest_id<prior.oldest_id);
          pages.set(d,{samples:(prior?.samples||[]).concat(data.samples),oldest_id:data.oldest_id,more});
          renderDiagnostics(data.diagnostics);
          chartData();
        }
      }
      loading=false;chartData();
    }catch(e){
      if(token!==revision)return;
      loading=false;chartData();
      el('message').textContent='Unable to load telemetry: '+e.message;
    }finally{
      if(token===revision)el('older').disabled=!hasOlder();
    }
  }
  function controls(){
    const box=el('series'),exports=el('exports');box.replaceChildren();exports.replaceChildren();
    for(const d of descriptors){
      const btn=document.createElement('button');btn.textContent=d.name;btn.style.setProperty('--trace',color(d));
      btn.setAttribute('aria-pressed',selected.has(d));btn.onclick=()=>{
        if(selected.delete(d)){if(axis===d)axis=[...selected].at(-1);}
        else{selected.add(d);axis=d;}
        controls();loadSamples(false,true);
      };box.append(btn);
      if(selected.has(d)){
        const a=document.createElement('a');a.href='/api/telemetry/export.csv?series_id='+d.id+'&limit=0';
        a.textContent=d.name+' CSV';exports.append(a);
      }
    }
  }
  async function loadSeries(){
    const res=await chartRequest('/api/telemetry/series?stats=0'),data=await res.json();
    if(!res.ok)throw Error(data.message||res.status);
    backend=data.backend==='sqlite'?'SQLite':data.backend==='csv'?'CSV':'Application store';
    descriptors=data.series||[];
    for(const sql of data.sql_reports||[])el('sql').add(new Option(sql,sql));
    el('sql-panel').hidden=!el('sql').length;
    for(const d of descriptors)el('query-series').add(new Option(d.name,d.id));
    applyDefaults(params.get('series'));
  }

  function applyDefaults(requested){
    let saved;
    try{saved=JSON.parse(localStorage.getItem(preference));}catch{}
    selected.clear();
    for(const d of descriptors){
      if(requested ? d.key===requested || String(d.id)===requested :
         Array.isArray(saved) ? saved.includes(d.key) : d.visible_by_default)selected.add(d);
    }
    if(!selected.size)for(const d of descriptors)if(d.visible_by_default)selected.add(d);
    axis=[...selected][0];controls();loadSamples();
  }
  el('save').onclick=()=>{
    if(!selected.size)return;
    try{
      localStorage.setItem(preference,JSON.stringify([...selected].map(d=>d.key)));
      el('message').textContent='Default traces saved for this browser.';
    }catch{el('message').textContent='Browser storage unavailable.';}
  };
  el('defaults').onclick=()=>{
    try{localStorage.removeItem(preference);applyDefaults();}
    catch{el('message').textContent='Browser storage unavailable.';}
  };
  el('query').onsubmit=async e=>{
    e.preventDefault();
    const args=new URLSearchParams({series_id:el('query-series').value,limit:el('size').value,stats:0});
    if(el('before').value)args.set('before_id',el('before').value);
    const url='/api/telemetry/samples?'+args;
    el('query-link').href=url;el('query-link').textContent='Open JSON';
    try{
      const response=await fetch(url,{cache:'no-store'});
      el('result').textContent=JSON.stringify(await response.json(),null,2);
    }catch(error){el('result').textContent=error.message;}
  };

  el('run-sql').addEventListener('click', async () => {
    try {
      const response = await fetch('/api/telemetry/sql', {method:'POST',body:new URLSearchParams({sql:el('sql').value})});
      if (!response.ok) throw new Error('HTTP ' + response.status);
      const data = await response.json();
      el('sql-result').textContent = JSON.stringify(data.rows,null,2);
    } catch (error) { el('sql-result').textContent = error.message; }
  });
  el('system-status').addEventListener('toggle', async () => {
    if (!el('system-status').open) return;
    try {
      const response = await fetch('/api/system', {cache:'no-store'});
      if (!response.ok) throw new Error('HTTP ' + response.status);
      el('system-json').textContent = JSON.stringify(await response.json(),null,2);
    } catch (error) { el('system-json').textContent = error.message; }
  });
  function refreshChart(){
    if(descriptors.length)return loadSamples();
    return loadSeries().catch(e=>{el('message').textContent=e.message;});
  }
  el('refresh').onclick=refreshChart;
  el('newest').onclick=()=>loadSamples();el('older').onclick=()=>loadSamples(true);
  el('limit').onchange=()=>loadSamples();
  if(params.get('compact')==='1')setInterval(()=>{
    if(!document.hidden && !loading && automatic && ![...pages.values()].some(p=>p.samples.length>32+Number(el('limit').value)))refreshChart();
  },300000);
  window.addEventListener('resize', drawChart);
  loadSeries().catch(error => { el('message').textContent = 'Unable to load series: ' + error.message; });
})();
</script>
</body>
</html>
)HTML";

} // namespace EspSystem

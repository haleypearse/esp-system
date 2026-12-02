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
table{width:100%;border-collapse:collapse;margin-top:18px;font-size:.88rem}
th,td{text-align:left;padding:6px 8px;border-bottom:1px solid #888;vertical-align:top}
th{font-weight:600}
td.numeric{text-align:right;font-variant-numeric:tabular-nums}
code{font-family:ui-monospace,SFMono-Regular,monospace}
.actions{display:flex;gap:8px;align-items:center}
body.compact{margin:8px auto;padding:0 8px}
body.compact h1,body.compact #summary,body.compact #diagnostics{display:none}
@media(max-width:620px){body{margin:14px auto}.toolbar{align-items:stretch}.toolbar label{flex:1 1 140px}canvas{height:230px}table{font-size:.78rem}}
</style>
</head>
<body>
<header>
  <h1>Telemetry</h1>
  <div class="muted"><small id="device">ESP System data store</small></div>
</header>
<details id="system-status"><summary>System status</summary>
  <p><a href="/api/system" target="_blank" rel="noopener">Open system JSON</a></p>
  <pre id="system-json" style="white-space:pre-wrap"></pre>
</details>
<div class="toolbar">
  <label>Series
    <select id="series" aria-label="Telemetry series"></select>
  </label>
  <label>Rows per page
    <select id="limit" aria-label="Rows per page">
      <option value="100">100</option>
      <option value="250" selected>250</option>
      <option value="500">500</option>
    </select>
  </label>
  <div class="actions">
    <button id="refresh" type="button">Refresh</button>
    <button id="newest" type="button">Newest</button>
    <button id="older" type="button" disabled>Older</button>
    <a id="csv" class="button" href="#">Export CSV</a>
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
<div id="message" role="status"></div>
<table>
  <thead><tr><th>Time</th><th>Value</th><th>Quality</th><th>Record</th></tr></thead>
  <tbody id="rows"></tbody>
</table>
<script>
(() => {
  const el = id => document.getElementById(id);
  const params = new URLSearchParams(location.search);
  let descriptors = [];
  let currentPage = [];
  let oldestId = null;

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
    return String(value) + (descriptor && descriptor.unit ? ' ' + descriptor.unit : '');
  }

  function chartValue(row) {
    if (typeof row.value === 'boolean') return row.value ? 1 : 0;
    if (typeof row.value === 'number' && Number.isFinite(row.value)) return row.value;
    return null;
  }

  function drawChart(rows) {
    const canvas = el('chart');
    const rect = canvas.getBoundingClientRect();
    const ratio = window.devicePixelRatio || 1;
    const width = Math.max(320, Math.floor(rect.width));
    const height = Math.max(180, Math.floor(rect.height));
    canvas.width = Math.floor(width * ratio);
    canvas.height = Math.floor(height * ratio);
    const ctx = canvas.getContext('2d');
    ctx.scale(ratio, ratio);
    ctx.fillStyle = '#fff';
    ctx.fillRect(0, 0, width, height);
    ctx.fillStyle = '#344556';
    ctx.strokeStyle = '#728397';

    const values = rows.map(chartValue).filter(v => v !== null);
    if (!values.length) {
      ctx.fillText('No valid numeric or Boolean observations in this page', 18, 28);
      return;
    }
    let min = Math.min(...values), max = Math.max(...values);
    if (min === max) { min -= 1; max += 1; }
    const left = 62, right = width - 14, top = 14, bottom = height - 28;
    const y = v => bottom - ((v - min) / (max - min)) * (bottom - top);

    ctx.font = '11px system-ui';
    ctx.lineWidth = 1;
    for (let i = 0; i <= 4; i++) {
      const value = min + (max - min) * i / 4;
      const py = y(value);
      ctx.globalAlpha = .3;
      ctx.beginPath(); ctx.moveTo(left, py); ctx.lineTo(right, py); ctx.stroke();
      ctx.globalAlpha = 1;
      ctx.textAlign = 'right';
      ctx.fillText(value.toPrecision(5), left - 8, py + 4);
    }

    ctx.beginPath();
    let started = false;
    rows.forEach((row, index) => {
      const value = chartValue(row);
      if (value === null) {
        started = false;
        return;
      }
      const px = left + (rows.length <= 1 ? 0 : index * (right-left) / (rows.length-1));
      const py = y(value);
      if (!started) { ctx.moveTo(px,py); ctx.fillRect(px-1.5,py-1.5,3,3); started = true; }
      else ctx.lineTo(px,py);
    });
    ctx.strokeStyle = '#00668c';
    ctx.lineWidth = 1.8;
    ctx.stroke();
    ctx.textAlign = 'left';
    ctx.fillText(String(max.toPrecision(5)), left, 11);
    ctx.textAlign = 'right';
    ctx.fillText(String(min.toPrecision(5)), right, height - 5);
  }

  function renderRows(rows, descriptor) {
    const body = el('rows');
    body.replaceChildren();
    rows.slice().reverse().forEach(row => {
      const tr = document.createElement('tr');
      const time = document.createElement('td');
      const value = document.createElement('td');
      const quality = document.createElement('td');
      const id = document.createElement('td');
      time.textContent = displayTime(row);
      value.textContent = valueText(row, descriptor);
      value.className = 'numeric';
      quality.textContent = qualityText(Number(row.quality_flags || 0));
      id.textContent = String(row.id);
      id.className = 'numeric';
      tr.append(time,value,quality,id);
      body.append(tr);
    });
  }

  function updateCsvLink(seriesId) {
    el('csv').href = '/api/telemetry/export.csv?series_id=' +
      encodeURIComponent(seriesId) + '&limit=0';
  }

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

  async function loadSamples(beforeId) {
    const seriesId = el('series').value;
    if (!seriesId) return;
    const limit = Number(el('limit').value);
    const query = new URLSearchParams({series_id:seriesId,limit:String(limit)});
    if (beforeId) query.set('before_id', String(beforeId));
    el('message').textContent = 'Reading stored observations…';
    try {
      const response = await fetch('/api/telemetry/samples?' + query.toString(), {cache:'no-store'});
      const data = await response.json();
      if (!response.ok) throw new Error(data.message || ('HTTP ' + response.status));
      renderDiagnostics(data.diagnostics);
      currentPage = Array.isArray(data.samples) ? data.samples : [];
      oldestId = data.oldest_id || null;
      const descriptor = descriptors.find(d => String(d.id) === String(seriesId));
      drawChart(currentPage.slice().reverse());
      renderRows(currentPage, descriptor);
      updateCsvLink(seriesId);
      el('older').disabled = currentPage.length < limit || !oldestId;
      el('summary').textContent = data.count + ' records in this page; ' +
        data.storage.observation_count + ' observations stored; stored data ' +
        data.storage.data_bytes + ' bytes; filesystem ' +
        data.storage.filesystem_used_bytes + ' / ' +
        data.storage.filesystem_total_bytes + ' bytes used.';
      if (data.store_result && data.store_result !== 'ok') {
        el('message').textContent = 'Storage query ended with ' + data.store_result +
          (data.diagnostics && data.diagnostics.last_message
            ? ': ' + data.diagnostics.last_message : '.');
      } else {
        el('message').textContent = currentPage.length ? '' :
          (data.diagnostics && data.diagnostics.last_message
            ? data.diagnostics.last_message : 'No observations in this series yet.');
      }
    } catch (error) {
      el('message').textContent = 'Unable to load telemetry: ' + error.message;
    }
  }

  async function loadSeries() {
    el('message').textContent = 'Loading series…';
    const response = await fetch('/api/telemetry/series', {cache:'no-store'});
    const data = await response.json();
    if (!response.ok) throw new Error(data.message || ('HTTP ' + response.status));
    for (const sql of data.sql_reports || []) el('sql').add(new Option(sql,sql));
    el('sql-panel').hidden = !el('sql').length;
    descriptors = data.series || [];
    const select = el('series');
    select.replaceChildren();
    descriptors.filter(d => d.kind !== 3).forEach(d => {
      const option = document.createElement('option');
      option.value = String(d.id);
      option.textContent = d.name + (d.unit ? ' (' + d.unit + ')' : '');
      select.append(option);
    });
    if (!select.options.length) {
      el('message').textContent = 'The store has no queryable value series.';
      return;
    }
    const requested = params.get('series');
    if (requested) {
      const match = descriptors.find(d => String(d.id) === requested || d.key === requested);
      if (match) select.value = String(match.id);
    }
    await loadSamples(null);
  }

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
  el('refresh').addEventListener('click', () => {
    if (el('series').value) loadSamples(null);
    else loadSeries().catch(error => { el('message').textContent = error.message; });
  });
  el('newest').addEventListener('click', () => loadSamples(null));
  el('older').addEventListener('click', () => { if (oldestId) loadSamples(oldestId); });
  el('series').addEventListener('change', () => loadSamples(null));
  el('limit').addEventListener('change', () => loadSamples(null));
  window.addEventListener('resize', () => drawChart(currentPage.slice().reverse()));
  loadSeries().catch(error => { el('message').textContent = 'Unable to load series: ' + error.message; });
})();
</script>
</body>
</html>
)HTML";

} // namespace EspSystem

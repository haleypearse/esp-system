#pragma once
#include <Arduino.h>
namespace EspSystem {
static const char kFilesystemPage[] PROGMEM = R"HTML(<!doctype html><meta name="viewport" content="width=device-width,initial-scale=1"><title>ESP System filesystem</title><style>body{font:16px system-ui;max-width:900px;margin:24px auto;padding:0 16px}button,a,td,th{padding:5px}pre{white-space:pre-wrap;overflow-wrap:anywhere}</style><a href="/">ESP System</a>  <section class="card">
    <h2>LittleFS file browser</h2>
    <div id="usage"></div><progress id="space" hidden style="width:100%" aria-label="LittleFS space used"></progress>
    <p class="small">Browse every entry in the persistent filesystem, preview text files (up to 16 KiB), or download complete files. The list is not restricted to CSV logs.</p>
    <div class="actions" style="align-items:center">
      <strong>Path: <code id="fsCurrentPath">/</code></strong>
      <button onclick="goFsParent()">Parent directory</button>
      <button onclick="loadFsDirectory()">Refresh directory</button>
    </div>
    <div class="tableWrap"><table>
      <thead><tr><th>Type</th><th>Name</th><th>Size</th><th>Action</th></tr></thead>
      <tbody id="fsEntries"><tr><td colspan="4">Loading filesystem…</td></tr></tbody>
    </table></div>
    <div class="actions"><strong id="fsPreviewName">No file selected</strong><a id="fsPreviewDownload" hidden>Download full file</a></div>
    <pre id="fsPreview">Select a text file to preview it.</pre>
    <div class="danger">
      <strong>Destructive operation:</strong> formatting erases every file and directory on this LittleFS partition. It is available here even when the filesystem is mounted but full.
      <div class="actions"><button onclick="formatFs()">Format / reset LittleFS</button></div>
    </div>
  </section>

<script>
const $=id=>document.getElementById(id);
function esc(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
async function requestJson(url,method='GET'){
  const r=await fetch(url,{method,cache:'no-store'});
  const body=await r.text();
  let data;try{data=JSON.parse(body)}catch{throw new Error(`HTTP ${r.status}: ${body}`)}
  if(!r.ok)throw new Error(data.error||`HTTP ${r.status}`);
  return data;
}
let fsCurrentPath="/";

async function loadFsDirectory(path=fsCurrentPath){
  $('fsEntries').innerHTML='<tr><td colspan="4">Loading…</td></tr>';
  try{
    const q=new URLSearchParams({path});
    const data=await requestJson('/api/filesystem/list?'+q);
    $('space').hidden=!data.total_bytes;
    if(data.total_bytes){
      $('space').max=data.total_bytes;
      $('space').value=data.used_bytes;
      $('usage').textContent=(data.total_bytes-data.used_bytes)+' bytes free of '+data.total_bytes;
    }
    fsCurrentPath=data.path||path;
    $('fsCurrentPath').textContent=fsCurrentPath;
    const entries=data.entries||[];
    $('fsEntries').innerHTML=entries.map(e=>{
      const action=e.directory
        ? '<button data-path="'+esc(e.path)+'" data-dir="1" onclick="openFsEntry(this)">Open</button>'
        : '<button data-path="'+esc(e.path)+'" data-dir="0" onclick="openFsEntry(this)">Preview</button> '+
          '<a href="/api/filesystem/download?'+new URLSearchParams({path:e.path})+'">Download</a>';
      return '<tr><td>'+(e.directory?'Directory':'File')+'</td><td>'+esc(e.name)+'</td>'+
        '<td>'+(e.directory?'—':Number(e.size)+' bytes')+'</td><td>'+action+'</td></tr>';
    }).join('')||'<tr><td colspan="4">This directory is empty.</td></tr>';
    if(data.truncated)$('fsEntries').insertAdjacentHTML('beforeend','<tr><td colspan="4">Listing limited to 64 entries.</td></tr>');
  }catch(e){
    $('usage').textContent='';$('space').hidden=true;
    $('fsEntries').innerHTML='<tr><td colspan="4">'+esc(e.message)+'</td></tr>';
  }
}
function openFsEntry(button){
  const path=button.dataset.path;
  if(button.dataset.dir==='1')loadFsDirectory(path);
  else previewFsFile(path);
}
function goFsParent(){
  if(fsCurrentPath==='/'){loadFsDirectory('/');return;}
  const slash=fsCurrentPath.lastIndexOf('/');
  loadFsDirectory(slash<=0?'/':fsCurrentPath.substring(0,slash));
}
async function previewFsFile(path){
  try{
    const q=new URLSearchParams({path});
    const response=await fetch('/api/filesystem/view?'+q,{cache:'no-store'});
    const body=await response.text();
    if(!response.ok)throw new Error(body);
    const truncated=response.headers.get('X-Preview-Truncated')==='1';
    $('fsPreviewName').textContent=path;
    $('fsPreview').textContent=body+(truncated?'\n\n[Preview truncated at 16 KiB. Download the full file above.]':'');
    $('fsPreviewDownload').href='/api/filesystem/download?'+q;
    $('fsPreviewDownload').hidden=false;
  }catch(e){
    $('fsPreviewName').textContent=path;
    $('fsPreview').textContent='Unable to preview: '+e.message;
    $('fsPreviewDownload').hidden=true;
  }
}

async function formatFs(){
  if(!confirm('FORMAT LittleFS? This permanently erases every file and directory on the filesystem. Continue?'))return;
  try{
    const r=await requestJson('/api/filesystem/format?confirm=ERASE','POST');
    if(!r.ok)throw new Error(r.error||'Filesystem format failed');
    await loadFsDirectory('/');

  }catch(e){alert(e.message)}
}
loadFsDirectory('/');
</script>)HTML";
}

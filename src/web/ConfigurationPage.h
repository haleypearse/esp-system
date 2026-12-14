#pragma once
#include <Arduino.h>
namespace EspSystem {
static const char kConfigurationPage[] PROGMEM = R"HTML(<!doctype html>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Device configuration</title>
<style>body{font:16px system-ui;margin:24px auto;max-width:800px;padding:0 16px}textarea{width:100%;height:58vh;box-sizing:border-box;font:15px monospace;padding:10px}button{padding:9px;margin:8px 6px 0 0}output{display:block;margin:10px 0}</style>
<a href="/">System</a><h2>Device configuration</h2>
<p>Save applies the complete document to this device. Keep the schema, revision and series keys. Browser-specific trace choices take precedence over device defaults.</p>
<details><summary>What do the telemetry settings control?</summary>
<p>Use visible for device defaults, precision for decimal places (−1 for automatic) and rangeSeconds for the first averaging window (0 disables summaries). Enumeration series require 0.</p>
<p>SQLite shares rawRows across series. It retires batchRows at a time, earlier under page pressure. fineBuckets and coarseBuckets are shared limits (256 combined). coarseFactor multiplies the window length. Smaller limits can discard older history at the next compaction.</p>
<p>CSV uses rangeSeconds for display only. Existing files keep their original readings.</p></details>
<textarea id="editor" aria-label="Device JSON" spellcheck="false" disabled></textarea>
<button id="save" disabled>Save to device</button><button id="reload">Reload from device</button>
<output id="result" role="status"></output>
<script>
const editor=document.getElementById('editor'),result=document.getElementById('result');
const save=document.getElementById('save'),reload=document.getElementById('reload');
let original='';
async function read(){
    const res=await fetch('/api/system/config',{cache:'no-store'});
    if(!res.ok)throw Error(await res.text());
    original=JSON.stringify(await res.json(),null,2);
    editor.value=original;
}
async function run(write){
    if(!write && editor.value!==original && !confirm('Discard unsaved edits?'))return;
    editor.disabled=save.disabled=reload.disabled=true;
    result.textContent=write?'Saving…':'Loading…';
    let message='';
    try{
        if(write){
            const body=JSON.stringify(JSON.parse(editor.value));
            const res=await fetch('/api/system/config',{method:'POST',headers:{'Content-Type':'application/json'},body});
            message=await res.text();
            if(!res.ok)throw Error(message);
        }
        await read();
        result.textContent=message;
    }catch(err){result.textContent=err.message;}
    finally{reload.disabled=false;editor.disabled=save.disabled=!original;}
}
reload.onclick=()=>run(false);
save.onclick=()=>run(true);
run(false);
</script>)HTML";
}

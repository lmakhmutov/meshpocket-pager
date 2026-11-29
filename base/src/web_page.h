#pragma once

#include <pgmspace.h>

// Served at "/". Talks to /api/* with fetch; the token field is only needed
// when API_TOKEN is set on the base.
const char kWebPage[] PROGMEM = R"HTML(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Pager base</title>
<style>
body{font-family:system-ui,sans-serif;max-width:640px;margin:0 auto;padding:16px;background:#fafafa;color:#222}
h1{font-size:1.3em;margin:0 0 4px}
#st{color:#666;font-size:.9em;margin-bottom:16px}
form{display:flex;flex-direction:column;gap:8px;margin-bottom:20px}
input,textarea,button{font:inherit;padding:8px;border:1px solid #bbb;border-radius:6px}
textarea{min-height:70px}
button{background:#2563eb;color:#fff;border:0;cursor:pointer}
.row{display:flex;gap:8px}.row input{flex:1;min-width:0}
table{width:100%;border-collapse:collapse;font-size:.9em}
td,th{padding:6px 4px;border-bottom:1px solid #ddd;text-align:left;vertical-align:top}
.queued,.sending{color:#a16207}.delivered{color:#2563eb}.read{color:#15803d}.failed{color:#b91c1c}
#err{color:#b91c1c;min-height:1.2em}
#cnt{color:#666;font-size:.85em;text-align:right}#cnt.over{color:#b91c1c}
</style></head><body>
<h1>Pager base</h1><div id="st">...</div>
<form id="f">
<textarea id="text" placeholder="Сообщение" required></textarea><div id="cnt">0/200 байт</div>
<div class="row"><input id="to" placeholder="ID пейджера (пусто: всем)" maxlength="4">
<input id="tok" type="password" placeholder="Токен API"></div>
<button>Отправить</button><div id="err"></div>
</form>
<table><thead><tr><th>#</th><th>Кому</th><th>Текст</th><th>Статус</th></tr></thead><tbody id="log"></tbody></table>
<script>
const $=id=>document.getElementById(id);
const names={queued:"в очереди",sending:"отправка",delivered:"доставлено",read:"прочитано",failed:"нет ответа"};
try{$("tok").value=localStorage.getItem("tok")||""}catch(e){}
function hdr(){const t=$("tok").value;return t?{"Authorization":"Bearer "+t}:{}}
// The pager limit is in UTF-8 bytes; Cyrillic letters take two each.
function bytes(){return new TextEncoder().encode($("text").value).length}
$("text").oninput=()=>{const n=bytes();$("cnt").textContent=n+"/200 байт";$("cnt").className=n>200?"over":""};
function esc(s){const d=document.createElement("div");d.textContent=s;return d.innerHTML}
async function refresh(){
 try{
  const s=await (await fetch("/api/status",{headers:hdr()})).json();
  $("st").textContent=s.error?s.error:`База ${s.id}, ${s.ip}, WiFi ${s.wifi_rssi} dBm, в очереди ${s.queued}`;
  const m=await (await fetch("/api/messages",{headers:hdr()})).json();
  if(Array.isArray(m))$("log").innerHTML=m.map(x=>`<tr><td>${x.seq}</td><td>${x.to}</td><td>${esc(x.text)}</td>`+
   `<td class="${x.state}">${names[x.state]||x.state}${x.from_pager?` (${x.from_pager}, ${x.rssi} dBm)`:""}</td></tr>`).join("");
 }catch(e){$("st").textContent="нет связи с базой"}
}
$("f").onsubmit=async e=>{
 e.preventDefault();$("err").textContent="";
 if(bytes()>200){$("err").textContent="Слишком длинно: больше 200 байт";return}
 try{localStorage.setItem("tok",$("tok").value)}catch(e){}
 const body={text:$("text").value};if($("to").value)body.to=$("to").value;
 const r=await fetch("/api/send",{method:"POST",headers:{"Content-Type":"application/json",...hdr()},body:JSON.stringify(body)});
 const j=await r.json();
 if(r.ok){$("text").value="";$("text").oninput()}else $("err").textContent=j.error||r.status;
 refresh();
};
refresh();setInterval(refresh,2000);
</script></body></html>)HTML";

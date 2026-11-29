#pragma once

#include <pgmspace.h>

// Both pages talk to /api/* with fetch. The token field is only needed when
// an API token is set; it is remembered in the browser.

#define PAGE_STYLE                                                                                      \
    "<style>"                                                                                           \
    "body{font-family:system-ui,sans-serif;max-width:680px;margin:0 auto;padding:16px;background:#fafafa;color:#222}" \
    "h1{font-size:1.3em;margin:0 0 4px}h2{font-size:1.05em;margin:24px 0 8px}"                          \
    "#st{color:#666;font-size:.9em;margin-bottom:16px}"                                                 \
    "form,.box{display:flex;flex-direction:column;gap:8px;margin-bottom:12px}"                          \
    "input,textarea,button,select{font:inherit;padding:8px;border:1px solid #bbb;border-radius:6px;background:#fff}" \
    "textarea{min-height:70px}button{background:#2563eb;color:#fff;border:0;cursor:pointer}"            \
    "button.sec{background:#e5e7eb;color:#222}.row{display:flex;gap:8px;flex-wrap:wrap}.row>*{flex:1;min-width:0}" \
    "table{width:100%;border-collapse:collapse;font-size:.9em}"                                         \
    "td,th{padding:6px 4px;border-bottom:1px solid #ddd;text-align:left;vertical-align:top}"            \
    ".queued,.sending{color:#a16207}.delivered{color:#2563eb}.read{color:#15803d}.failed{color:#b91c1c}" \
    ".err{color:#b91c1c;min-height:1.2em}.ok{color:#15803d}.note{color:#666;font-size:.85em}"           \
    "#cnt{color:#666;font-size:.85em;text-align:right}#cnt.over{color:#b91c1c}a{color:#2563eb}"         \
    "</style>"

#define PAGE_COMMON_JS                                                                                  \
    "const $=id=>document.getElementById(id);"                                                          \
    "function tok(){try{return localStorage.getItem('tok')||''}catch(e){return ''}}"                     \
    "function hdr(json){const h=json?{'Content-Type':'application/json'}:{};const t=tok();if(t)h['Authorization']='Bearer '+t;return h}" \
    "async function get(u){return (await fetch(u,{headers:hdr()})).json()}"                              \
    "async function post(u,b){const r=await fetch(u,{method:'POST',headers:hdr(true),body:JSON.stringify(b)});return [r,await r.json()]}" \
    "function esc(s){const d=document.createElement('div');d.textContent=s==null?'':s;return d.innerHTML.replace(/\"/g,'&quot;')}"

const char kWebPage[] PROGMEM = R"HTML(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Pager base</title>)HTML" PAGE_STYLE R"HTML(</head><body>
<h1>Pager base</h1><div id="st">...</div>

<form id="f">
<textarea id="text" placeholder="Сообщение" required></textarea><div id="cnt">0/200 байт</div>
<input id="to" list="pl" placeholder="Кому: имя или ID (пусто: всем)">
<datalist id="pl"></datalist>
<button>Отправить</button><div id="err" class="err"></div>
</form>
<table><thead><tr><th>#</th><th>Кому</th><th>Текст</th><th>Статус</th></tr></thead><tbody id="log"></tbody></table>

<h2>Пейджеры</h2>
<table><thead><tr><th>Имя</th><th>ID</th><th>Сигнал</th><th>Слышали</th></tr></thead><tbody id="pagers"></tbody></table>
<p><a href="/setup">Настройки базы</a></p>

<script>)HTML" PAGE_COMMON_JS R"HTML(
const names={queued:"в очереди",sending:"отправка",delivered:"доставлено",read:"прочитано",failed:"нет ответа"};
function who(id,name){return esc(name||id)}
// The pager limit is in UTF-8 bytes; Cyrillic letters take two each.
function bytes(){return new TextEncoder().encode($("text").value).length}
$("text").oninput=()=>{const n=bytes();$("cnt").textContent=n+"/200 байт";$("cnt").className=n>200?"over":""};
async function refresh(){
 try{
  const s=await get("/api/status");
  const e=s.sensor||{};
  const envText=e.temp_c!=null?`, ${e.temp_c} °C, ${e.humidity} %, ${e.pressure_hpa} гПа`:e.type=="BMP280"?", найден BMP280 (не поддерживается: нет влажности)":"";
  $("st").textContent=s.error?s.error+" (токен задаётся в настройках)":`База ${s.id}, ${s.ip}, ${s.freq_mhz.toFixed(3)} МГц, режим ${s.mode_name}, ${s.power_dbm} дБм, WiFi ${s.wifi_rssi} dBm, в очереди ${s.queued}`+(s.time?`, ${s.time}`:"")+envText;
  const m=await get("/api/messages");
  if(Array.isArray(m))$("log").innerHTML=m.map(x=>`<tr><td>${x.seq}</td><td>${x.to=="all"?"всем":who(x.to,x.to_name)}</td><td>${esc(x.text)}</td>`+
   `<td class="${x.state}">${names[x.state]||x.state}${x.from_pager?` (${who(x.from_pager,x.from_name)}, ${x.rssi} dBm)`:""}</td></tr>`).join("");
  const p=await get("/api/pagers");
  if(Array.isArray(p)){
   $("pagers").innerHTML=p.map(x=>`<tr><td>${esc(x.name||"-")}</td><td>${x.id}</td><td>${x.rssi!=null?x.rssi+" dBm":"-"}</td>`+
    `<td>${x.seen_s_ago!=null?Math.round(x.seen_s_ago/60)+" мин назад":"до перезагрузки"}</td></tr>`).join("");
   $("pl").innerHTML=p.map(x=>`<option value="${esc(x.name||x.id)}">`).join("");
  }
 }catch(e){$("st").textContent="нет связи с базой"}
}
$("f").onsubmit=async e=>{
 e.preventDefault();$("err").textContent="";
 if(bytes()>200){$("err").textContent="Слишком длинно: больше 200 байт";return}
 const body={text:$("text").value};if($("to").value)body.to=$("to").value;
 const [r,j]=await post("/api/send",body);
 if(r.ok){$("text").value="";$("text").oninput()}else $("err").textContent=j.error||r.status;
 refresh();
};
refresh();setInterval(refresh,3000);
</script></body></html>)HTML";

const char kSetupPage[] PROGMEM = R"HTML(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Base setup</title>)HTML" PAGE_STYLE R"HTML(</head><body>
<h1>Настройки базы</h1><div id="st">...</div>

<h2>Wi-Fi</h2>
<div class="box">
<div class="row"><input id="ssid" list="nets" placeholder="Сеть (SSID)"><button class="sec" id="wscan" type="button">Найти сети</button></div>
<datalist id="nets"></datalist>
<input id="wpass" type="password" placeholder="Пароль Wi-Fi (пусто: оставить сохранённый)">
<label class="note"><input id="wopen" type="checkbox"> открытая сеть без пароля</label>
<button id="wsave" type="button">Сохранить и подключиться</button>
<div id="wmsg" class="err"></div>
</div>

<h2>Радио</h2>
<div class="box">
<div class="row"><input id="freq" list="freqs" placeholder="Частота, МГц (869.525)" inputmode="decimal">
<button class="sec" id="scan" type="button">Сканировать эфир</button></div>
<datalist id="freqs">
<option value="869.525">EU868 869.4-869.65: 10% эфира, до 27 дБм</option>
<option value="868.100">EU868 868.0-868.6: 1% эфира, до 14 дБм</option>
<option value="868.300">EU868 868.0-868.6: 1% эфира, до 14 дБм</option>
<option value="868.500">EU868 868.0-868.6: 1% эфира, до 14 дБм</option>
<option value="867.100">EU868 865-868: 1% эфира, до 14 дБм</option>
<option value="867.500">EU868 865-868: 1% эфира, до 14 дБм</option>
<option value="867.900">EU868 865-868: 1% эфира, до 14 дБм</option>
<option value="864.500">RU 864-865: до 14 дБм</option>
<option value="868.900">RU 868.7-869.2: до 14 дБм</option>
<option value="869.100">RU 868.7-869.2: до 14 дБм</option>
</datalist>
<select id="mode"></select>
<input id="power" type="number" step="1" placeholder="Мощность, дБм (-9..22)">
<div class="note">Мощность у каждого устройства своя. Что разрешено, зависит от страны и частоты: в EU868 почти везде
14 дБм (25 мВт), в подполосе 869.4-869.65 МГц до 27 дБм; железо даёт не больше 22 дБм. Частота и режим должны
совпадать на всех базах и пейджерах.</div>
<div class="note">Режим: чем выше SF, тем дальше связь, но пакет дольше в эфире (на максимальном до 5-9 с на длинное
сообщение) и приём на пейджере тратит больше батареи (на максимальном примерно в 4 раза). Каждая ступень даёт около
+2.5 дБ, максимальный против среднего примерно вдвое дальше на открытой местности.</div>
<div id="scanst" class="note"></div>
<table id="scant" hidden><thead><tr><th>МГц</th><th>Шум ср.</th><th>Пик</th><th>LoRa</th><th></th></tr></thead><tbody id="scanr"></tbody></table>
<div class="row"><input id="key" placeholder="Ключ: 32 hex (пусто: общий ключ)" maxlength="32"><button class="sec" id="gen" type="button">Сгенерировать</button></div>
<button id="rsave" type="button">Сохранить радио</button>
<div id="rmsg" class="err"></div>
<div class="note">Частота, режим и ключ должны совпадать на всех базах и пейджерах. На пейджере они задаются в CONFIG.TXT на диске PAGER.
Скан проходит всю полосу 863-870 МГц шагом 125 кГц (около 35 с); вверху самые тихие частоты.</div>
</div>

<h2>Конфиг для пейджера</h2>
<div class="box">
<input id="pname" placeholder="Имя пейджера (до 16 байт, кириллица по 2 байта)">
<button id="pdl" type="button">Скачать CONFIG.TXT</button>
<div id="pmsg" class="err"></div>
<div class="note">Частота, режим, мощность и ключ берутся с базы (сохранённые), мощность потом можно поправить в файле. Подключи пейджер по USB, появится диск PAGER.
Скачай файл, скопируй его на диск PAGER с заменой и извлеки диск: пейджер покажет "Настройки сохранены".
Файл должен называться ровно CONFIG.TXT (браузер может назвать повторную загрузку "CONFIG (1).TXT").
Из окна входа в сеть на телефоне скачивание не работает: открой эту страницу в обычном браузере.</div>
</div>

<h2>База</h2>
<div class="box">
<div class="row"><div id="btime" class="note" style="align-self:center">Время базы: ...</div>
<button class="sec" id="tsync" type="button">Взять время с этого устройства</button></div>
<input id="host" placeholder="Имя хоста (pager-base)">
<select id="tz">
<option value="EET-2">Калининград (UTC+2)</option><option value="MSK-3">Москва (UTC+3)</option>
<option value="SAMT-4">Самара (UTC+4)</option><option value="YEKT-5">Екатеринбург (UTC+5)</option>
<option value="OMST-6">Омск (UTC+6)</option><option value="KRAT-7">Новосибирск, Красноярск (UTC+7)</option>
<option value="IRKT-8">Иркутск (UTC+8)</option><option value="YAKT-9">Якутск (UTC+9)</option>
<option value="VLAT-10">Владивосток (UTC+10)</option><option value="MAGT-11">Магадан (UTC+11)</option>
<option value="PETT-12">Камчатка (UTC+12)</option>
</select>
<input id="newtok" type="password" placeholder="Новый токен API (пусто: без токена)">
<button id="bsave" type="button">Сохранить</button>
<div id="bmsg" class="err"></div>
<input id="tok" type="password" placeholder="Текущий токен API, если задан">
<div class="row"><button class="sec" id="reboot" type="button">Перезагрузить базу</button><a href="/" style="align-self:center">К сообщениям</a></div>
</div>

<script>)HTML" PAGE_COMMON_JS R"HTML(
try{$("tok").value=tok()}catch(e){}
$("tok").onchange=()=>{try{localStorage.setItem("tok",$("tok").value)}catch(e){};load()};
const netNames={connecting:"подключается",online:"подключена",ap:"точка доступа (сеть не подключена)",ap_trying:"подключается, точка доступа ещё работает",ap_linger:"подключена, точка доступа скоро выключится"};
function msg(id,r,j,ok){$(id).className=r.ok?"ok":"err";$(id).textContent=r.ok?ok:(j.error||r.status)}
async function load(){
 const s=await get("/api/settings");
 if(s.error){$("st").textContent=s.error+": введи текущий токен внизу";return}
 $("st").textContent=`Wi-Fi: ${netNames[s.wifi_state]||s.wifi_state}`+(s.wifi_ssid?` (${s.wifi_ssid})`:"")+(s.wifi_connected?`, IP ${s.ip}`:"")+`. Точка доступа: ${s.ap_ssid}`;
 if(document.activeElement!==$("ssid")&&!$("ssid").value)$("ssid").value=s.wifi_ssid;
 if(!$("mode").options.length){
  $("freq").value=s.freq;$("power").value=s.power;$("key").value=s.key;$("host").value=s.hostname;
  $("mode").innerHTML=s.modes.map((m,i)=>`<option value="${i}">Режим ${i}: ${m.name} (SF${m.sf})</option>`).join("");
  $("mode").value=s.mode;
  if(![...$("tz").options].some(o=>o.value==s.timezone))$("tz").add(new Option(s.timezone,s.timezone));
  $("tz").value=s.timezone;
 }
}
$("wscan").onclick=async()=>{
 $("wmsg").className="note";$("wmsg").textContent="Ищу сети...";
 const n=await get("/api/wifi/scan");
 if(!Array.isArray(n)){$("wmsg").className="err";$("wmsg").textContent=n.error;return}
 $("nets").innerHTML=n.map(x=>`<option value="${esc(x.ssid)}">${x.rssi} dBm${x.open?", открытая":""}</option>`).join("");
 $("wmsg").textContent=`Найдено сетей: ${n.length}. Выбери в поле "Сеть".`;
};
$("wsave").onclick=async()=>{
 const b={wifi_ssid:$("ssid").value.trim()};
 if($("wopen").checked)b.wifi_pass="";else if($("wpass").value)b.wifi_pass=$("wpass").value;
 const [r,j]=await post("/api/settings",b);
 msg("wmsg",r,j,"Сохранено. База подключается; новый IP будет на её экране. Точка доступа выключится через минуту после подключения.");
};
$("gen").onclick=()=>{const a=new Uint8Array(16);crypto.getRandomValues(a);$("key").value=[...a].map(b=>b.toString(16).padStart(2,"0")).join("")};
$("rsave").onclick=async()=>{
 const [r,j]=await post("/api/settings",{freq:$("freq").value.trim(),mode:+$("mode").value,power:+$("power").value,key:$("key").value.trim()});
 msg("rmsg",r,j,"Сохранено. Поменяй CONFIG.TXT на пейджерах.");
};
$("bsave").onclick=async()=>{
 const b={hostname:$("host").value.trim(),timezone:$("tz").value};
 if($("newtok").value)b.api_token=$("newtok").value;
 const [r,j]=await post("/api/settings",b);
 if(r.ok&&b.api_token){try{localStorage.setItem("tok",b.api_token)}catch(e){};$("tok").value=b.api_token}
 msg("bmsg",r,j,"Сохранено.");
};
const srcNames={ntp:"по NTP",browser:"с браузера",none:"не задано"};
async function loadTime(){
 const s=await get("/api/status");if(s.error)return;
 $("btime").textContent=`Время базы: ${s.time||"не задано"} (${srcNames[s.time_source]||s.time_source})`;
}
$("tsync").onclick=async()=>{
 const [r,j]=await post("/api/time",{unix_ms:Date.now()});
 msg("bmsg",r,j,"Время установлено. Пейджеры возьмут его при следующем запросе времени.");loadTime();
};
$("reboot").onclick=async()=>{if(!confirm("Перезагрузить базу?"))return;const [r,j]=await post("/api/reboot",{});msg("bmsg",r,j,"Перезагружается...")};

// Same text the pager writes itself (config.cpp formatConfig), CRLF.
let saved=null;
function pagerConfig(){
 const name=$("pname").value.trim();
 if(new TextEncoder().encode(name).length>16)throw "Имя длиннее 16 байт";
 if(/[#\r\n]/.test(name))throw "Имя не должно содержать # и переводы строк";
 return ["# Настройки пейджера. Сохрани файл и извлеки диск, пейджер применит их сам.","#",
  "# name: имя на экране и на базе, до 16 байт (кириллица занимает 2 байта)","name="+name,"#",
  `# freq: частота в МГц (${saved.freq_min.toFixed(3)}..${saved.freq_max.toFixed(3)}), должна совпадать с базой`,"freq="+saved.freq,"#",
  `# power: мощность передачи в дБм (${saved.power_min}..${saved.power_max}), у каждого устройства своя.`,"#   Какая мощность разрешена, зависит от страны и частоты.","power="+saved.power,"#",
  "# mode: режим передачи, должен совпадать с базой","#   0 = быстрый (SF7), 1 = средний (SF9), 2 = дальний (SF11),",
  "#   3 = максимальный (SF12, дальше всего, но приём тратит в ~4 раза больше)","mode="+saved.mode,"#",
  "# key: 32 hex-символа, тот же, что на базе.","# Пусто: общий ключ по умолчанию, сообщения может прочитать кто угодно.","key="+saved.key,""].join("\r\n");
}
async function withConfig(fn){
 $("pmsg").className="err";$("pmsg").textContent="";
 try{
  saved=await get("/api/settings");if(saved.error)throw saved.error;
  await fn(new Blob([pagerConfig()],{type:"text/plain"}));
 }catch(e){$("pmsg").textContent=e.message||e}
}
$("pdl").onclick=()=>withConfig(async b=>{
 const a=document.createElement("a");a.href=URL.createObjectURL(b);a.download="CONFIG.TXT";a.click();
 setTimeout(()=>URL.revokeObjectURL(a.href),1000);
 $("pmsg").className="ok";$("pmsg").textContent="Скачан CONFIG.TXT: скопируй его на диск PAGER с заменой и извлеки диск.";
});

let scanTimer=null;
async function pollScan(){
 const s=await get("/api/scan");if(s.error)return;
 $("scanst").textContent={idle:"",queued:"Ждём, пока база освободится...",running:`Сканирую ${s.progress+1} из ${s.total}...`,done:"Готово. Показаны 12 самых тихих частот."}[s.state]||"";
 if(s.results&&s.results.length){
  $("scant").hidden=false;
  // Quietest first: least LoRa activity, then lowest average noise.
  const top=[...s.results].sort((a,b)=>a.lora_pct-b.lora_pct||a.rssi_avg-b.rssi_avg).slice(0,12);
  $("scanr").innerHTML=top.map(x=>`<tr><td>${x.freq}</td>`+
   `<td>${x.rssi_avg} dBm</td><td>${x.rssi_max} dBm</td><td>${x.lora_pct}%</td>`+
   `<td><button class="sec" type="button" onclick="$('freq').value='${x.freq}'">выбрать</button></td></tr>`).join("");
 }
 if(s.state=="queued"||s.state=="running")scanTimer=setTimeout(pollScan,1000);
}
$("scan").onclick=async()=>{const [r,j]=await post("/api/scan",{});if(!r.ok){$("scanst").textContent=j.error;return}clearTimeout(scanTimer);pollScan()};
load();loadTime();pollScan();setInterval(load,5000);setInterval(loadTime,5000);
</script></body></html>)HTML";

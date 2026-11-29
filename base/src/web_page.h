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
    ".err{color:#b91c1c;min-height:1.2em}#nets button{text-align:left;background:#fff;color:#222;border:1px solid #bbb}.ok{color:#15803d}.note{color:#666;font-size:.85em}"           \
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
<h1 id="h">Pager base</h1><div id="st">...</div>

<form id="f">
<textarea id="text" placeholder="Сообщение" required></textarea><div id="cnt">0/200 байт</div>
<input id="to" list="pl" placeholder="Кому: имя или ID (пусто: всем)">
<datalist id="pl"></datalist>
<button>Отправить</button><div id="err" class="err"></div>
</form>
<table><thead><tr><th>#</th><th>Кому</th><th>Текст</th><th>Статус</th></tr></thead><tbody id="log"></tbody></table>

<h2>Пейджеры</h2>
<table><thead><tr><th>Имя</th><th>ID</th><th>Сигнал</th><th>Батарея</th><th>Слышали</th><th></th></tr></thead><tbody id="pagers"></tbody></table>
<div id="perr" class="err"></div>
<div class="note">Новый пейджер добавляется на странице настроек: "Конфиг для пейджера". Имя ждёт, пока пейджер с этим конфигом не выйдет на связь.</div>
<p><a href="/setup">Настройки базы</a> · <a href="/pager.uf2">Скачать прошивку пейджера</a></p>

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
  const envText=e.temp_c!=null?`, ${e.type} ${e.temp_c} °C`+(e.humidity!=null?`, ${e.humidity} %`:"")+`, ${e.pressure_hpa} гПа`:"";
  if(!s.error){document.title=s.name;$("h").textContent=s.name}
  $("st").textContent=s.error?s.error+" (токен задаётся в настройках)":`${s.id}, ${s.ip}, ${s.freq_mhz.toFixed(3)} МГц, режим ${s.mode_name}, ${s.power_dbm} дБм, WiFi ${s.wifi_rssi} dBm, в очереди ${s.queued}`+(s.time?`, ${s.time}`:"")+envText;
  const m=await get("/api/messages");
  if(Array.isArray(m))$("log").innerHTML=m.map(x=>`<tr><td>${x.seq}</td><td>${x.to=="all"?"всем":who(x.to,x.to_name)}</td><td>${esc(x.text)}</td>`+
   `<td class="${x.state}">${names[x.state]||x.state}${x.from_pager?` (${who(x.from_pager,x.from_name)}, ${x.rssi} dBm)`:""}</td></tr>`).join("");
  const p=await get("/api/pagers");
  if(Array.isArray(p)){
   $("pagers").innerHTML=p.map(x=>{
    const seen=x.seen_s_ago!=null?Math.round(x.seen_s_ago/60)+" мин назад":x.last_seen?new Date(x.last_seen*1000).toLocaleString():x.id?"давно":"-";
    const ref=esc(x.id||x.name);
    return `<tr><td>${esc(x.name||"-")}${x.reported?`<br><span class="note">на пейджере: ${esc(x.reported)}</span>`:""}</td>`+
     `<td>${x.id||'<span class="note">ждёт подключения</span>'}</td><td>${x.rssi!=null?x.rssi+" dBm":"-"}</td>`+
     // Under ~3.5 V a Li-ion cell is nearly empty.
     `<td${x.battery_mv&&x.battery_mv<3500?' class="failed"':""}>${x.battery_mv?(x.battery_mv/1000).toFixed(2)+" В"+(x.battery_mv<3500?" (разряжен)":""):"-"}</td><td>${seen}</td>`+
     `<td><button class="sec" type="button" onclick="renamePager('${ref}',${!!x.id})">имя</button> `+
     `<button class="sec" type="button" onclick="deletePager('${ref}',${!!x.id},'${esc(x.name||"")}')">удалить</button></td></tr>`}).join("");
   $("pl").innerHTML=p.filter(x=>x.id).map(x=>`<option value="${esc(x.name||x.id)}">`).join("");
  }
 }catch(e){$("st").textContent="нет связи с базой"}
}
async function pagerAction(b){
 $("perr").textContent="";
 const [r,j]=await post("/api/pagers",b);
 if(!r.ok)$("perr").textContent=j.error||r.status;
 refresh();
}
function renamePager(ref,bound){
 const n=prompt("Новое имя (до 16 байт). На экране пейджера оно появится после перепрошивки прошивкой с настройками.");
 if(n)pagerAction(bound?{action:"rename",id:ref,new_name:n.trim()}:{action:"rename",name:ref,new_name:n.trim()});
}
function deletePager(ref,bound,name){
 const need=name||ref;
 const typed=prompt(`Удалить пейджер "${need}" из базы? Сообщения по имени на него перестанут уходить.\nДля подтверждения введи: ${need}`);
 if(typed===null)return;
 if(typed.trim()!==need){$("perr").textContent="Подтверждение не совпало, пейджер не удалён";return}
 pagerAction(bound?{action:"delete",id:ref,confirm:typed.trim()}:{action:"delete",name:ref,confirm:typed.trim()});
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
<div class="row"><input id="ssid" placeholder="Сеть (SSID)"><button class="sec" id="wscan" type="button">Найти сети</button></div>
<div id="nets" class="box"></div>
<input id="wpass" type="password" placeholder="Пароль Wi-Fi (пусто: оставить сохранённый)">
<label class="note"><input id="wopen" type="checkbox"> открытая сеть без пароля</label>
<select id="ipmode"><option value="dhcp">IP-адрес автоматически (DHCP)</option><option value="static">Статический IP</option></select>
<div id="ipbox" class="box" hidden>
<div class="row"><input id="sip" placeholder="IP (192.168.1.50)"><input id="sgw" placeholder="Шлюз (192.168.1.1)"></div>
<div class="row"><input id="smask" placeholder="Маска (255.255.255.0)"><input id="sdns" placeholder="DNS (пусто: шлюз)"></div>
<div class="note">Если ошибся и база пропала из сети: удержи PRG 10 секунд, вернётся DHCP и откроется точка доступа.</div>
</div>
<button id="wsave" type="button">Сохранить и подключиться</button>
<div id="wmsg" class="err"></div>
</div>

<h2>Радио</h2>
<div class="box">
<select id="region"></select>
<div class="row"><select id="chan"></select><input id="freq" placeholder="Частота, МГц (869.525)" inputmode="decimal" hidden>
<button class="sec" id="scan" type="button">Сканировать эфир</button></div>
<select id="mode"></select>
<input id="power" type="number" step="1" placeholder="Мощность, дБм">
<div id="chinfo" class="note"></div>
<div class="note">Регион задаёт список каналов и потолок мощности на каждом; скан идёт по каналам региона.
"Без ограничений": любая частота 863-870 МГц и до 22 дБм, за законность отвечаешь сам. Частота и режим должны
совпадать на всех базах и пейджерах, мощность у каждого устройства своя.</div>
<div class="note">Режим: чем выше SF, тем дальше связь, но пакет дольше в эфире (на максимальном до 5-9 с на длинное
сообщение) и приём на пейджере тратит больше батареи (на максимальном примерно в 4 раза). Каждая ступень даёт около
+2.5 дБ, максимальный против среднего примерно вдвое дальше на открытой местности.</div>
<div id="scanst" class="note"></div>
<table id="scant" hidden><thead><tr><th>МГц</th><th>Шум ср.</th><th>Пик</th><th>LoRa</th><th></th></tr></thead><tbody id="scanr"></tbody></table>
<div class="row"><input id="key" placeholder="Ключ: 32 hex (пусто: сгенерировать новый)" maxlength="32"><button class="sec" id="gen" type="button">Сгенерировать</button></div>
<button id="rsave" type="button">Сохранить радио</button>
<div id="rmsg" class="err"></div>
<div class="note">Частота, режим и ключ должны совпадать на всех базах и пейджерах. Пейджер получает их с прошивкой, выпущенной базой (раздел ниже).
Скан проходит каналы выбранного региона (без ограничений: всю полосу шагом 125 кГц); вверху самые тихие.</div>
</div>

<h2>Выпуск пейджера</h2>
<div class="box">
<input id="pname" placeholder="Имя пейджера (до 16 байт, кириллица по 2 байта)">
<button id="pfw" type="button">Скачать прошивку с настройками</button>
<div id="pmsg" class="err"></div>
<div class="note">В прошивку вшиваются имя и сохранённые настройки радио этой базы (частота, режим, мощность, ключ),
имя сразу заносится в список пейджеров. Дважды нажми reset на пейджере, появится диск, скопируй на него
meshpocket-configured.uf2. Пейджер прошьётся, покажет "Настройки из прошивки применены" и выйдет на связь.
После смены частоты, режима или ключа на базе пейджеры нужно перевыпустить.
Из окна входа в сеть на телефоне скачивание не работает: открой эту страницу в обычном браузере.</div>
</div>

<h2>MQTT</h2>
<div class="box">
<div class="row"><input id="mhost" placeholder="Брокер (пусто: MQTT выключен)"><input id="mport" type="number" placeholder="Порт (1883)"></div>
<div class="row"><input id="muser" placeholder="Логин (необязательно)"><input id="mpass" type="password" placeholder="Пароль (пусто: оставить)"></div>
<input id="mtopic" placeholder="Префикс топиков (пусто: pager/<ID базы>)">
<button id="msave" type="button">Сохранить MQTT</button>
<div id="mmsg" class="err"></div>
<div class="note">Отправка: публикуй в &lt;префикс&gt;/send JSON {"text":"...","to":"Маша"} или просто текст (всем).
База публикует &lt;префикс&gt;/message (статусы сообщений), /status (online/offline), /info, /env, /pagers.</div>
</div>

<h2>Прошивки и резервная копия</h2>
<div class="box">
<div class="note" id="fwinfo"></div>
<a href="/pager.uf2">Скачать прошивку пейджера без настроек (meshpocket.uf2)</a>
<div class="row"><button class="sec" id="exp" type="button">Экспорт конфигурации</button>
<label class="sec" style="padding:8px;border-radius:6px;background:#e5e7eb;text-align:center;cursor:pointer">Импорт конфигурации<input id="imp" type="file" accept=".json,application/json" hidden></label></div>
<div id="xmsg" class="err"></div>
<div class="note">Прошивка пейджера собрана вместе с прошивкой этой базы: шей их вместе. Экспорт содержит пароль Wi-Fi,
ключ сети, токен API и пароль MQTT, храни файл бережно. После импорта база перезагрузится.</div>
</div>

<h2>База</h2>
<div class="box">
<div class="row"><div id="btime" class="note" style="align-self:center">Время базы: ...</div>
<button class="sec" id="tsync" type="button">Взять время с этого устройства</button></div>
<input id="bname" placeholder="Имя базы (видно в вебе и MQTT), например Кухня">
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
 if(s.freq_moved_from)$("rmsg").textContent=`Частота ${s.freq_moved_from.toFixed(3)} МГц не входит в каналы региона, база перешла на ${s.freq}. Выбери канал и перевыпусти прошивку пейджеров.`;
 $("st").textContent=`Wi-Fi: ${netNames[s.wifi_state]||s.wifi_state}`+(s.wifi_ssid?` (${s.wifi_ssid})`:"")+(s.wifi_connected?`, IP ${s.ip}`:"")+`. Точка доступа: ${s.ap_ssid}`;
 if(document.activeElement!==$("ssid")&&!$("ssid").value)$("ssid").value=s.wifi_ssid;
 if(!$("mode").options.length){
  $("ipmode").value=s.ip_mode;$("sip").value=s.static_ip;$("sgw").value=s.gateway;$("smask").value=s.netmask;$("sdns").value=s.dns;
  $("ipbox").hidden=s.ip_mode!=="static";
  $("bname").value=s.base_name;
  $("mhost").value=s.mqtt_host;$("mport").value=s.mqtt_port;$("muser").value=s.mqtt_user;$("mtopic").value=s.mqtt_topic;
  regionsData=s.regions;
  $("region").innerHTML=s.regions.map(r=>`<option value="${r.id}">${esc(r.name)}</option>`).join("");
  $("region").value=s.region;fillChannels(s.freq);
  $("power").value=s.power;powerInfo();
  $("key").value=s.key;$("host").value=s.hostname;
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
 // A visible list: <datalist> suggestions do not show in captive-portal
 // windows and many mobile browsers.
 n.sort((a,b)=>b.rssi-a.rssi);
 $("nets").innerHTML=n.map(x=>{const bars=x.rssi>-60?"▂▄▆":x.rssi>-72?"▂▄":"▂";
  return `<button type="button" data-ssid="${esc(x.ssid)}" data-open="${x.open?1:0}">${bars} ${esc(x.ssid)} <span class="note">${x.rssi} dBm${x.open?", открытая":""}</span></button>`}).join("");
 $("wmsg").textContent=n.length?`Найдено сетей: ${n.length}. Нажми на свою.`:"Сетей не найдено, попробуй ещё раз.";
};
$("nets").onclick=e=>{
 const b=e.target.closest("button");if(!b)return;
 $("ssid").value=b.dataset.ssid;$("wopen").checked=b.dataset.open==="1";
 $("nets").innerHTML="";$("wmsg").className="note";$("wmsg").textContent=`Выбрана сеть ${b.dataset.ssid}. Введи пароль и нажми "Сохранить и подключиться".`;
 $("wpass").focus();
};
$("ipmode").onchange=()=>{$("ipbox").hidden=$("ipmode").value!=="static"};
$("wsave").onclick=async()=>{
 const b={wifi_ssid:$("ssid").value,ip_mode:$("ipmode").value,ip:$("sip").value.trim(),gateway:$("sgw").value.trim(),netmask:$("smask").value.trim(),dns:$("sdns").value.trim()};
 if($("wopen").checked)b.wifi_pass="";else if($("wpass").value)b.wifi_pass=$("wpass").value;
 const [r,j]=await post("/api/settings",b);
 msg("wmsg",r,j,"Сохранено. База подключается; новый IP будет на её экране. Точка доступа выключится через минуту после подключения.");
};
$("gen").onclick=()=>{const a=new Uint8Array(16);crypto.getRandomValues(a);$("key").value=[...a].map(b=>b.toString(16).padStart(2,"0")).join("")};
$("rsave").onclick=async()=>{
 const custom=!curRegion().channels.length;
 const [r,j]=await post("/api/settings",{region:$("region").value,freq:custom?$("freq").value.trim():$("chan").value,
  mode:+$("mode").value,power:+$("power").value,key:$("key").value.trim()});
 msg("rmsg",r,j,"Сохранено. Перевыпусти прошивку пейджеров (раздел \"Выпуск пейджера\").");
};
$("bsave").onclick=async()=>{
 const b={base_name:$("bname").value.trim(),hostname:$("host").value.trim(),timezone:$("tz").value};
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
$("msave").onclick=async()=>{
 const b={mqtt_host:$("mhost").value.trim(),mqtt_port:+($("mport").value||1883),mqtt_user:$("muser").value.trim(),mqtt_topic:$("mtopic").value.trim()};
 if($("mpass").value)b.mqtt_pass=$("mpass").value;
 const [r,j]=await post("/api/settings",b);msg("mmsg",r,j,"Сохранено, база переподключается к брокеру.");
};
$("exp").onclick=async()=>{
 $("xmsg").textContent="";
 const r=await fetch("/api/export",{headers:hdr()});
 if(!r.ok){$("xmsg").className="err";$("xmsg").textContent=(await r.json()).error||r.status;return}
 const name=(r.headers.get("Content-Disposition")||"").match(/filename="([^"]+)"/);
 const a=document.createElement("a");a.href=URL.createObjectURL(await r.blob());a.download=name?name[1]:"base-config.json";a.click();
};
$("imp").onchange=async()=>{
 const f=$("imp").files[0];if(!f)return;
 if(!confirm("Заменить настройки и список пейджеров из файла "+f.name+"? База перезагрузится."))return;
 let body;try{body=JSON.parse(await f.text())}catch(e){$("xmsg").className="err";$("xmsg").textContent="Файл не JSON";return}
 const [r,j]=await post("/api/import",body);msg("xmsg",r,j,"Импортировано, база перезагружается.");
};
async function loadFw(){
 const s=await get("/api/status");if(s.error)return;
 $("fwinfo").textContent=`Прошивка базы собрана ${s.firmware_built}. Прошивка пейджера: ${s.pager_firmware_bytes?Math.round(s.pager_firmware_bytes/1024)+" КБ":"не встроена"}.`+
  (s.mqtt_connected?" MQTT подключён.":"");
}
$("reboot").onclick=async()=>{if(!confirm("Перезагрузить базу?"))return;const [r,j]=await post("/api/reboot",{});msg("bmsg",r,j,"Перезагружается...")};

$("pfw").onclick=async()=>{
 $("pmsg").className="err";$("pmsg").textContent="";
 const name=$("pname").value.trim();
 if(!name){$("pmsg").textContent="Введи имя пейджера";return}
 if(new TextEncoder().encode(name).length>16){$("pmsg").textContent="Имя длиннее 16 байт";return}
 $("pmsg").className="note";$("pmsg").textContent="Готовлю прошивку...";
 const r=await fetch("/api/pager/release",{method:"POST",headers:hdr(true),body:JSON.stringify({name})});
 if(!r.ok){$("pmsg").className="err";$("pmsg").textContent=(await r.json()).error||r.status;return}
 const a=document.createElement("a");a.href=URL.createObjectURL(await r.blob());a.download="meshpocket-configured.uf2";a.click();
 $("pmsg").className="ok";$("pmsg").textContent="Скачано. Дважды нажми reset на пейджере и скопируй файл на появившийся диск.";
};
// Region and channel pickers. A region with channels shows a list; the
// custom region shows a free frequency field.
let regionsData=[];
function curRegion(){return regionsData.find(r=>r.id===$("region").value)||{channels:[]}}
function fillChannels(freq){
 const r=curRegion(),custom=!r.channels.length;
 $("chan").hidden=custom;$("freq").hidden=!custom;
 if(custom){$("freq").value=freq||$("freq").value;}
 else{
  $("chan").innerHTML=r.channels.map(c=>`<option value="${c.freq}">${c.freq} МГц · до ${c.max_dbm} дБм${c.duty_pct?` · ${c.duty_pct}% эфира`:""}</option>`).join("");
  if(freq&&r.channels.some(c=>c.freq===freq))$("chan").value=freq;
 }
 powerInfo();
}
function powerInfo(){
 const r=curRegion();
 const c=r.channels.find(c=>c.freq===$("chan").value);
 const max=c?c.max_dbm:22;
 $("power").min=-9;$("power").max=max;
 if(+$("power").value>max)$("power").value=max;
 let t=c?`Канал ${c.freq} МГц: мощность до ${c.max_dbm} дБм`+(c.duty_pct?`, не больше ${c.duty_pct}% времени в эфире`:"")+".":"Мощность от -9 до 22 дБм.";
 // With ~1-2 s preambles one message is 1-12 s on air; 0.1 % is 3.6 s an hour.
 if(c&&c.duty_pct&&c.duty_pct<10)t+=` Внимание: с длинной преамбулой пейджера на ${c.duty_pct}% помещается лишь несколько сообщений в час`+(+$("mode").value>=2?", на дальних режимах почти ни одного":"")+". Для активной работы лучше 869.525 МГц (10%).";
 $("chinfo").textContent=t;
}
$("region").onchange=()=>fillChannels("");
$("chan").onchange=powerInfo;
$("mode").addEventListener("change",powerInfo);

let scanTimer=null;
async function pollScan(){
 const s=await get("/api/scan");if(s.error)return;
 $("scanst").textContent={idle:"",queued:"Ждём, пока база освободится...",running:`Сканирую ${s.progress+1} из ${s.total}...`,done:"Готово. Вверху самые тихие частоты (до 12)."}[s.state]||"";
 if(s.results&&s.results.length){
  $("scant").hidden=false;
  // Quietest first: least LoRa activity, then lowest average noise.
  const top=[...s.results].sort((a,b)=>a.lora_pct-b.lora_pct||a.rssi_avg-b.rssi_avg).slice(0,12);
  $("scanr").innerHTML=top.map(x=>`<tr><td>${x.freq}</td>`+
   `<td>${x.rssi_avg} dBm</td><td>${x.rssi_max} dBm</td><td>${x.lora_pct}%</td>`+
   `<td><button class="sec" type="button" onclick="pickFreq('${x.freq}')">выбрать</button></td></tr>`).join("");
 }
 if(s.state=="queued"||s.state=="running")scanTimer=setTimeout(pollScan,1000);
}
function pickFreq(f){if(curRegion().channels.length){$("chan").value=f;powerInfo()}else $("freq").value=f}
$("scan").onclick=async()=>{const [r,j]=await post("/api/scan",{});if(!r.ok){$("scanst").textContent=j.error;return}clearTimeout(scanTimer);pollScan()};
load();loadTime();loadFw();pollScan();setInterval(load,5000);setInterval(loadTime,5000);
</script></body></html>)HTML";

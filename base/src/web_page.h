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
    "button.sec{background:#e5e7eb;color:#222}button:disabled{opacity:.45;cursor:default}.row{display:flex;gap:8px;flex-wrap:wrap}.row>*{flex:1;min-width:0}" \
    "table{width:100%;border-collapse:collapse;font-size:.9em}"                                         \
    "td,th{padding:6px 4px;border-bottom:1px solid #ddd;text-align:left;vertical-align:top}"            \
    ".queued,.sending{color:#a16207}.delivered{color:#2563eb}.read{color:#15803d}.failed{color:#b91c1c}" \
    ".err{color:#b91c1c;min-height:1.2em}#nets button{text-align:left;background:#fff;color:#222;border:1px solid #bbb}.fw{display:flex;gap:4px;align-items:center;flex:1;min-width:0}.fw>input,.fw>select{flex:1;min-width:0}.hb{background:#e5e7eb;color:#222;border-radius:50%;width:28px;height:28px;padding:0;flex:none;font-weight:bold}.help{background:#eef4ff;border-left:3px solid #2563eb;padding:6px 8px;font-size:.85em;color:#333}.row>.help{flex-basis:100%}[hidden]{display:none!important}.ok{color:#15803d}tr.picked td{background:#dcfce7}.flash{outline:3px solid #16a34a}.note{color:#666;font-size:.85em}"           \
    "#cnt{color:#666;font-size:.85em;text-align:right}#cnt.over{color:#b91c1c}td.txt{overflow-wrap:anywhere;white-space:pre-wrap;width:50%}a{color:#2563eb}"         \
    "</style>"

#define PAGE_COMMON_JS                                                                                  \
    "const $=id=>document.getElementById(id);"                                                          \
    "function tok(){try{return localStorage.getItem('tok')||''}catch(e){return ''}}"                     \
    "function hdr(json){const h=json?{'Content-Type':'application/json'}:{};const t=tok();if(t)h['Authorization']='Bearer '+t;return h}" \
    "async function get(u){return (await fetch(u,{headers:hdr()})).json()}"                              \
    "async function post(u,b){const r=await fetch(u,{method:'POST',headers:hdr(true),body:JSON.stringify(b)});return [r,await r.json()]}" \
    "function esc(s){const d=document.createElement('div');d.textContent=s==null?'':s;return d.innerHTML.replace(/\"/g,'&quot;').replace(/'/g,'&#39;')}"

const char kWebPage[] PROGMEM = R"HTML(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Pager base</title>)HTML" PAGE_STYLE R"HTML(</head><body>
<h1 id="h">Pager base</h1><div id="st">...</div>

<form id="f">
<textarea id="text" placeholder="Сообщение" required></textarea><div id="cnt">0/200</div>
<select id="to" title="Кому"><option value="*">Всем пейджерам</option></select>
<button>Отправить</button><div id="err" class="err"></div>
</form>
<table><thead><tr><th>#</th><th>Кому</th><th>Текст</th><th>Статус</th></tr></thead><tbody id="log"></tbody></table>

<h2>Пейджеры</h2>
<table><thead><tr><th>Имя</th><th>ID</th><th>Связь</th><th>Батарея</th><th>Доставка</th><th>Слышали</th><th></th></tr></thead><tbody id="pagers"></tbody></table>
<div id="perr" class="err"></div>
<h2>Тест дальности</h2>
<div class="box">
<div class="row"><select id="rtto" title="Пейджер"><option value="">Пейджер</option></select><input id="rtn" type="number" min="1" max="50" value="20" title="сколько пингов">
<input id="rti" type="number" min="2" max="60" value="5" title="интервал, с"></div>
<div class="row"><button id="rtgo" type="button">Начать</button><button class="sec" id="rtstop" type="button" disabled>Стоп</button></div>
<div id="rtst" class="note">Пинги по одному, без повторов: видно, сколько доходит и какой сигнал в обе стороны. Пейджер их не показывает.</div>
<table id="rtt" hidden><thead><tr><th>#</th><th>Итог</th><th>База слышит</th><th>Пейджер слышит</th></tr></thead><tbody id="rtr"></tbody></table>
</div>
<div class="note">Новый пейджер добавляется на странице настроек: "Конфиг для пейджера". Имя ждёт, пока пейджер с этим конфигом не выйдет на связь.</div>
<p><a href="/setup">Настройки базы</a> · <a href="/pager.uf2">Скачать прошивку пейджера</a></p>

<script>)HTML" PAGE_COMMON_JS R"HTML(
const names={queued:"в очереди",sending:"отправка",delivered:"доставлено",read:"прочитано",failed:"нет ответа"};
function who(id,name){return esc(name||id)}
// Bytes on air (pager_proto.h encodeText): ASCII, Russian letters and the
// common typography take one byte, any other character one plus its UTF-8 length.
const oneByte=new Set([..."…€‘’“”•–—«°№»"].map(c=>c.codePointAt(0)));
function chBytes(ch){
 const c=ch.codePointAt(0);
 return c<128||(c>=0x410&&c<=0x44F)||c===0x401||c===0x451||oneByte.has(c)?1:1+new TextEncoder().encode(ch).length;
}
function bytes(){let n=0;for(const ch of $("text").value)n+=chBytes(ch);return n}
// Input past the limit is cut off, so what is typed is what gets sent. Only the
// newly inserted part is trimmed (found against the last accepted value), and
// not while a keyboard is still composing a word.
let lastText="";
function limitText(){
 const t=$("text"),v=t.value;
 let n=bytes();
 if(n>200){
  let pre=0;while(pre<v.length&&pre<lastText.length&&v[pre]===lastText[pre])pre++;
  let suf=0;while(suf<v.length-pre&&suf<lastText.length-pre&&v[v.length-1-suf]===lastText[lastText.length-1-suf])suf++;
  const head=v.slice(0,pre),tail=v.slice(v.length-suf);
  let room=200;for(const ch of head+tail)room-=chBytes(ch);
  let mid="";for(const ch of v.slice(pre,v.length-suf)){const b=chBytes(ch);if(b>room)break;room-=b;mid+=ch}
  t.value=head+mid+tail;t.setSelectionRange(head.length+mid.length,head.length+mid.length);n=bytes();
 }
 lastText=t.value;
 $("cnt").textContent=`${n}/200`+(n>=200?": больше не поместится":"");$("cnt").className=n>=200?"over":"";
}
$("text").oninput=e=>{if(!(e&&e.isComposing))limitText()};
$("text").addEventListener("compositionend",limitText);
async function refresh(){
 try{
  const s=await get("/api/status");
  const e=s.sensor||{};
  const envText=e.temp_c!=null?`, ${e.type} ${e.temp_c} °C`+(e.humidity!=null?`, ${e.humidity} %`:"")+`, ${e.pressure_hpa} гПа`:"";
  if(!s.error){document.title=s.name;$("h").textContent=s.name}
  $("st").textContent=s.error?s.error+" (токен задаётся в настройках)":`${s.id}, ${s.ip}, ${s.freq_mhz.toFixed(3)} МГц, режим ${s.mode_name}, ${s.power_dbm} дБм, WiFi ${s.wifi_rssi} dBm, в очереди ${s.queued}`+(s.time?`, ${s.time}`:"")+envText+
   `, эфир ${(s.airtime_hour_ms/1000).toFixed(1)} с за час`+(s.airtime_limit_ms?` из ${(s.airtime_limit_ms/1000).toFixed(0)}`:"");
  const m=await get("/api/messages");
  if(Array.isArray(m))$("log").innerHTML=m.map(x=>`<tr><td>${x.seq}</td><td>${x.to=="all"?"всем":who(x.to,x.to_name)}</td><td class="txt">${esc(x.text)}</td>`+
   `<td class="${x.state}">${names[x.state]||x.state}${x.from_pager?` (${who(x.from_pager,x.from_name)}, ${x.rssi} dBm)`:""}</td></tr>`).join("");
  const p=await get("/api/pagers");
  if(Array.isArray(p)){
   // Buttons carry the pager in data attributes, read by one delegated
   // handler: names arrive by radio and import, so never splice them into JS.
   $("pagers").innerHTML=p.map(x=>{
    const ago=x.seen_s_ago!=null?x.seen_s_ago:x.last_seen?Date.now()/1000-x.last_seen:null;
    const seen=x.seen_s_ago!=null?Math.round(x.seen_s_ago/60)+" мин назад":x.last_seen?new Date(x.last_seen*1000).toLocaleString():x.id?"давно":"-";
    const quiet=x.id&&(ago==null||ago>3*3600);  // nothing heard for 3 h
    const link=x.rssi!=null?`${x.rssi} dBm`+(x.pager_rssi!=null?` / ${x.pager_rssi} dBm`:""):"-";
    const deliv=x.msgs?`${x.acked}/${x.msgs}, ${x.avg_tries} попыт.`:"-";
    const attrs=`data-ref="${esc(x.id||x.name)}" data-bound="${x.id?1:0}" data-name="${esc(x.name||"")}"`;
    return `<tr><td>${esc(x.name||"-")}${x.reported?`<br><span class="note">на пейджере: ${esc(x.reported)}</span>`:""}`+
     (x.outdated?`<br><span class="failed">нужно перевыпустить</span>`:"")+`</td>`+
     `<td>${x.id||'<span class="note">ждёт подключения</span>'}</td><td title="база слышит пейджер / пейджер слышит базу">${link}</td>`+
     // Under ~3.5 V a Li-ion cell is nearly empty.
     `<td${x.battery_mv&&x.battery_mv<3500?' class="failed"':""}>${x.battery_mv?(x.battery_mv/1000).toFixed(2)+" В"+(x.battery_mv<3500?" (разряжен)":""):"-"}</td>`+
     `<td>${deliv}</td><td${quiet?' class="failed"':""}>${seen}</td>`+
     `<td><button class="sec" type="button" data-act="rename" ${attrs}>имя</button> `+
     `<button class="sec" type="button" data-act="delete" ${attrs}>удалить</button></td></tr>`}).join("");
   pagerPickers(p);
  }
 }catch(e){$("st").textContent="нет связи с базой"}
}
// "Кому" and the range-test pager come from the registry, keyed by ID so a
// rename keeps the choice. Rebuilt only when the list changes, so an open
// dropdown is not reset by the refresh. If the chosen pager disappears, the
// picker falls back to "choose", never to "all".
let pickerKey="";
function pagerPickers(p){
 const opts=p.map(x=>({v:x.id||"",t:x.name?`${x.name} (${x.id||"ждёт подключения"})`:x.id,ok:!!x.id}));
 const key=JSON.stringify(opts);if(key===pickerKey)return;pickerKey=key;
 const fill=(sel,head)=>{const keep=sel.value;
  sel.innerHTML=head+opts.map(o=>`<option value="${esc(o.v)}"${o.ok?"":" disabled"}>${esc(o.t)}</option>`).join("");
  sel.value=keep==="*"||opts.some(o=>o.ok&&o.v===keep)?keep:""};
 fill($("to"),'<option value="">Выбери получателя</option><option value="*">Всем пейджерам</option>');
 fill($("rtto"),`<option value="">${opts.some(o=>o.ok)?"Выбери пейджер":"Нет пейджеров на связи"}</option>`);
}
$("pagers").onclick=e=>{
 const b=e.target.closest("button[data-act]");if(!b)return;
 const bound=b.dataset.bound==="1";
 if(b.dataset.act==="rename")renamePager(b.dataset.ref,bound);else deletePager(b.dataset.ref,bound,b.dataset.name);
};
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
let rtTimer=null;
async function rtPoll(){
 const s=await get("/api/rangetest");if(s.error)return;
 $("rtgo").disabled=!!s.running;$("rtstop").disabled=!s.running;
 if(s.sent){
  $("rtt").hidden=false;
  $("rtr").innerHTML=s.results.slice().reverse().map(x=>`<tr><td>${x.n}</td><td class="${x.state=="ok"?"read":x.state=="lost"?"failed":"sending"}">${{ok:"дошёл",lost:"потерян",waiting:"ждём"}[x.state]}</td>`+
   `<td>${x.rssi!=null?x.rssi+" dBm, SNR "+x.snr:"-"}</td><td>${x.pager_rssi!=null?x.pager_rssi+" dBm, SNR "+x.pager_snr:"-"}</td></tr>`).join("");
  $("rtst").textContent=`${s.running?"Идёт":"Готово"}: ${s.sent} из ${s.count}, дошло ${s.delivered_pct}%`;
 }
 clearTimeout(rtTimer);if(s.running)rtTimer=setTimeout(rtPoll,1500);
}
$("rtgo").onclick=async()=>{
 if(!$("rtto").value){$("rtst").textContent="Выбери пейджер";return}
 $("rtgo").disabled=true;  // until rtPoll sees the result, so a double tap cannot start twice
 const [r,j]=await post("/api/rangetest",{to:$("rtto").value,count:+$("rtn").value,interval:+$("rti").value});
 if(!r.ok)$("rtst").textContent=r.status===409?"Тест уже идёт: дождись конца или нажми Стоп":j.error;
 rtPoll();
};
$("rtstop").onclick=async()=>{await post("/api/rangetest",{action:"stop"});rtPoll()};
rtPoll();
$("f").onsubmit=async e=>{
 e.preventDefault();$("err").textContent="";
 if(bytes()>200){$("err").textContent="Слишком длинно: больше 200 символов (эмодзи и редкие знаки считаются за несколько)";return}
 const to=$("to").value;if(!to){$("err").textContent="Выбери получателя";return}
 const body={text:$("text").value};if(to!=="*")body.to=to;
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
<div class="row"><input id="ssid" data-help="Имя домашней Wi-Fi сети, к которой подключится база. Нажми &quot;Найти сети&quot; и выбери из списка, или впиши вручную." placeholder="Сеть (SSID)"><button class="sec" id="wscan" type="button">Найти сети</button></div>
<div id="nets" class="box"></div>
<input id="wpass" data-help="Пароль этой сети. Пустое поле оставляет сохранённый пароль; для сети без пароля поставь галочку ниже." type="password" placeholder="Пароль Wi-Fi (пусто: оставить сохранённый)">
<label class="note"><input id="wopen" type="checkbox"> открытая сеть без пароля</label>
<select id="ipmode" data-help="DHCP: роутер сам выдаст базе адрес (смотри его на экране базы). Статический: адрес всегда один и тот же, удобно для закладок и MQTT. Если ошибёшься, удержи PRG 10 секунд, вернётся DHCP."><option value="dhcp">IP-адрес автоматически (DHCP)</option><option value="static">Статический IP</option></select>
<div id="ipbox" class="box" hidden>
<div class="row"><input id="sip" data-help="Постоянный адрес базы в домашней сети, вне диапазона, который раздаёт DHCP роутера." placeholder="IP (192.168.1.50)"><input id="sgw" data-help="Адрес роутера (обычно 192.168.1.1 или 192.168.0.1). Должен быть в той же подсети, что и IP базы." placeholder="Шлюз (192.168.1.1)"></div>
<div class="row"><input id="smask" data-help="Маска подсети, почти всегда 255.255.255.0." placeholder="Маска (255.255.255.0)"><input id="sdns" data-help="DNS-сервер для имён (NTP, MQTT по имени). Пусто: используется роутер." placeholder="DNS (пусто: шлюз)"></div>
<div class="note">Если ошибся и база пропала из сети: удержи PRG 10 секунд, вернётся DHCP и откроется точка доступа.</div>
</div>
<button id="wsave" type="button">Сохранить и подключиться</button>
<div id="wmsg" class="err"></div>
</div>

<h2>Радио</h2>
<div class="box">
<select id="region" data-help="Страна или набор правил для радио. От него зависят доступные каналы и потолок мощности на каждом. &quot;Без ограничений&quot;: любая частота 863-870 МГц, за законность отвечаешь сам."></select>
<div class="row"><select id="chan" data-help="Частота связи. Должна совпадать на всех базах и пейджерах; после смены пейджеры нужно перевыпустить. Самые тихие каналы подскажет &quot;Сканировать эфир&quot;."></select><input id="freq" data-help="Частота связи в МГц (863.063-869.937). Должна совпадать на всех базах и пейджерах; после смены пейджеры нужно перевыпустить." placeholder="Частота, МГц (869.525)" inputmode="decimal" hidden>
<button class="sec" id="scan" type="button">Сканировать эфир</button></div>
<select id="mode" data-help="Скорость против дальности (SF). Быстрый: короткие пакеты, ближняя связь. Максимальный: примерно вдвое дальше среднего, но пакет до 10 с в эфире и приём на пейджере тратит в ~4 раза больше. Общий для всех: после смены перевыпусти пейджеры."></select>
<select id="cr" data-help="Избыточность для исправления ошибок. 4/5: самые короткие пакеты, 4/8: самые помехоустойчивые и на ~60% длиннее. Общий для всех: после смены перевыпусти пейджеры."><option value="5">Кодирование 4/5 (быстрее)</option><option value="6">Кодирование 4/6</option><option value="7">Кодирование 4/7</option><option value="8">Кодирование 4/8 (надёжнее)</option></select>
<select id="wake" data-help="Как часто пейджер просыпается послушать эфир. Реже (4 с): пейджер тратит меньше батареи, но сообщение идёт на несколько секунд дольше и занимает эфир дольше. Авто: 1 с на быстрых режимах, 1.5-2 с на дальних. Общий для всех: после смены перевыпусти пейджеры."><option value="0">Пробуждение пейджера: авто</option><option value="1000">Пробуждение раз в 1 с (быстрее доставка)</option><option value="2000">Пробуждение раз в 2 с</option><option value="4000">Пробуждение раз в 4 с (экономнее батарея)</option></select>
<input id="power" data-help="Мощность передатчика базы в дБм (14 дБм = 25 мВт). Больше: дальше, но выше расход и помехи соседям. Потолок зависит от канала и региона; правила считают мощность вместе с антенной, так что с антенной сильнее штатной ставь меньше." type="number" step="1" placeholder="Мощность базы, дБм">
<input id="ppower" data-help="Мощность передатчика пейджеров (их подтверждений). Вшивается при выпуске; каждый дБм сверху расходует батарею пейджера: 22 дБм тратят на передачу примерно в 2.5 раза больше, чем 14. Потолок зависит от канала." type="number" step="1" placeholder="Мощность пейджеров, дБм">
<div id="chinfo" class="note"></div>
<div class="note">Регион задаёт список каналов и потолок мощности на каждом; скан идёт по каналам региона, выбранного в списке (сохранять его до скана не нужно).
"Без ограничений": любая частота 863-870 МГц и до 22 дБм, за законность отвечаешь сам. Частота и режим должны
совпадать на всех базах и пейджерах, мощность у каждого устройства своя.</div>
<div class="note">Режим: чем выше SF, тем дальше связь, но пакет дольше в эфире (на максимальном до 5-9 с на длинное
сообщение) и приём на пейджере тратит больше батареи (на максимальном примерно в 4 раза). Каждая ступень даёт около
+2.5 дБ, максимальный против среднего примерно вдвое дальше на открытой местности.</div>
<div id="scanst" class="note"></div>
<table id="scant" hidden><thead><tr><th>МГц</th><th>Шум ср.</th><th>Пик</th><th>LoRa</th><th></th></tr></thead><tbody id="scanr"></tbody></table>
<div class="row"><input id="key" data-help="Ключ шифрования сети (32 hex-символа). Без него сообщения не прочитать и не подделать. Общий для всех: после смены перевыпусти пейджеры. Пустое поле: база сгенерирует новый." placeholder="Ключ: 32 hex (пусто: сгенерировать новый)" maxlength="32"><button class="sec" id="gen" type="button">Сгенерировать</button></div>
<button id="rsave" type="button">Сохранить радио</button>
<div id="rmsg" class="err"></div>
<div class="note">Частота, режим и ключ должны совпадать на всех базах и пейджерах. Пейджер получает их с прошивкой, выпущенной базой (раздел ниже).
Скан проходит каналы выбранного региона (без ограничений: всю полосу шагом 125 кГц); вверху самые тихие.</div>
</div>

<h2>Выпуск пейджера</h2>
<div class="box">
<input id="pname" data-help="Имя нового пейджера: его увидишь на экране пейджера, в списке пейджеров и сможешь слать ему сообщения по имени. До 16 байт (8 русских букв)." placeholder="Имя пейджера (до 16 байт, кириллица по 2 байта)">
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
<div class="row"><input id="mhost" data-help="Адрес MQTT-брокера (например, Home Assistant или Mosquitto). Пусто: MQTT выключен." placeholder="Брокер (пусто: MQTT выключен)"><input id="mport" data-help="Порт брокера, обычно 1883." type="number" placeholder="Порт (1883)"></div>
<div class="row"><input id="muser" data-help="Логин на брокере, если он требует авторизацию." placeholder="Логин (необязательно)"><input id="mpass" data-help="Пароль на брокере. Пустое поле оставляет сохранённый." type="password" placeholder="Пароль (пусто: оставить)"></div>
<input id="mtopic" data-help="Начало всех топиков базы. Пусто: pager/<ID базы>. Отправка сообщений: <префикс>/send." placeholder="Префикс топиков (пусто: pager/<ID базы>)">
<label class="note"><input id="mha" type="checkbox"> Автообнаружение в Home Assistant: батарея и сигнал пейджеров, датчик базы и отправка сообщений появятся в HA сами</label>
<button id="msave" type="button">Сохранить MQTT</button>
<div id="mmsg" class="err"></div>
<div class="note">Отправка: публикуй в &lt;префикс&gt;/send JSON {"text":"...","to":"Маша"} или просто текст (всем).
База публикует &lt;префикс&gt;/message (статусы сообщений), /status (online/offline), /info, /env, /pagers.</div>
</div>

<h2>Устройства I2C</h2>
<div class="box">
<div id="i2cdev" class="note">...</div>
<table><thead><tr><th>Шина</th><th>Адрес</th><th>Что это</th></tr></thead><tbody id="i2cr"></tbody></table>
<div class="note">Список собирается при включении базы; после подключения нового модуля перезагрузи базу.
Схема подключения: docs/i2c-wiring.svg в исходниках проекта.</div>
</div>

<h2>Прошивки и резервная копия</h2>
<div class="box">
<div class="note" id="fwinfo"></div>
<a href="/pager.uf2">Скачать прошивку пейджера без настроек (meshpocket.uf2)</a>
<label class="sec" style="padding:8px;border-radius:6px;background:#e5e7eb;text-align:center;cursor:pointer">Обновить прошивку базы<input id="ota" type="file" accept=".bin" hidden></label>
<div id="umsg" class="err"></div>
<div class="row"><button class="sec" id="exp" type="button">Экспорт конфигурации</button>
<label class="sec" style="padding:8px;border-radius:6px;background:#e5e7eb;text-align:center;cursor:pointer">Импорт конфигурации<input id="imp" type="file" accept=".json,application/json" hidden></label></div>
<label class="note"><input id="keepid" type="checkbox" checked> При импорте сохранить имя, адрес и префикс MQTT этой базы (для размножения баз).
Сними, только если восстанавливаешь эту же базу: со снятой галочкой она возьмёт имя и статический IP из файла, и две базы с одним адресом сломают сеть.</label>
<div id="xmsg" class="err"></div>
<div class="note">Обновление базы: выбери base-merged.bin. После записи база перезагрузится; настройки, список пейджеров
и журнал сохраняются. Пока новая прошивка не проработает минуту с подключённым Wi-Fi, любая перезагрузка (зависание, сбой,
выключение питания) вернёт прежнюю. Обновлять можно только из домашней сети, открыв базу по IP или по имени .local.</div>
<div class="note">Прошивка пейджера собрана вместе с прошивкой этой базы: шей их вместе. Экспорт содержит пароль Wi-Fi,
ключ сети, токен API и пароль MQTT, храни файл бережно. После импорта база перезагрузится.</div>
</div>

<h2>База</h2>
<div class="box">
<div class="row"><div id="btime" class="note" style="align-self:center">Время базы: ...</div>
<button class="sec" id="tsync" type="button">Взять время с этого устройства</button></div>
<select id="oledoff" data-help="Экран базы может выгореть, если месяцами показывает одно и то же. Здесь можно гасить его после простоя; любое событие или нажатие PRG включает снова."><option value="0">Экран базы: всегда включён</option><option value="10">гасить через 10 мин</option><option value="60">гасить через 1 ч</option></select>
<input id="bname" data-help="Имя этой базы, чтобы различать несколько баз: в заголовке страницы, в API и MQTT." placeholder="Имя базы (видно в вебе и MQTT), например Кухня">
<input id="host" data-help="Имя в сети: база будет доступна как http://<имя>.local/. Латиница, цифры и дефис." placeholder="Имя хоста (pager-base)">
<select id="tz" data-help="Часовой пояс для часов на базе и на пейджерах.">
<option value="EET-2">Калининград (UTC+2)</option><option value="MSK-3">Москва (UTC+3)</option>
<option value="SAMT-4">Самара (UTC+4)</option><option value="YEKT-5">Екатеринбург (UTC+5)</option>
<option value="OMST-6">Омск (UTC+6)</option><option value="KRAT-7">Новосибирск, Красноярск (UTC+7)</option>
<option value="IRKT-8">Иркутск (UTC+8)</option><option value="YAKT-9">Якутск (UTC+9)</option>
<option value="VLAT-10">Владивосток (UTC+10)</option><option value="MAGT-11">Магадан (UTC+11)</option>
<option value="PETT-12">Камчатка (UTC+12)</option>
</select>
<input id="newtok" data-help="Пароль для API и веб-страниц. Если задан, без него ничего не отправить и не настроить. Пусто: доступ без пароля для всех в сети." type="password" placeholder="Новый токен API (пусто: без токена)">
<button id="bsave" type="button">Сохранить</button>
<div id="bmsg" class="err"></div>
<input id="tok" data-help="Если на базе уже задан токен, впиши его здесь, чтобы страница могла работать. Хранится только в этом браузере." type="password" placeholder="Текущий токен API, если задан">
<div class="row"><button class="sec" id="reboot" type="button">Перезагрузить базу</button><a href="/" style="align-self:center">К сообщениям</a></div>
</div>

<script>)HTML" PAGE_COMMON_JS R"HTML(
// "?" next to every field with data-help: tap to show the explanation.
document.querySelectorAll("[data-help]").forEach(el=>{
 const w=document.createElement("div");w.className="fw";w.hidden=el.hidden;
 el.parentNode.insertBefore(w,el);w.appendChild(el);el.hidden=false;
 const b=document.createElement("button");b.type="button";b.className="hb";b.textContent="?";b.title=el.dataset.help;
 const box=document.createElement("div");box.className="help";box.hidden=true;box.textContent=el.dataset.help;
 b.onclick=()=>{box.hidden=!box.hidden};w.appendChild(b);w.after(box);
});
// Shows or hides a field together with its "?" wrapper.
function vis(id,show){const el=$(id),w=el.parentElement.classList.contains("fw")?el.parentElement:el;w.hidden=!show}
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
  $("mha").checked=s.ha_discovery;$("oledoff").value=String(s.oled_off_min);
  regionsData=s.regions;
  $("region").innerHTML=s.regions.map(r=>`<option value="${r.id}">${esc(r.name)}</option>`).join("");
  $("region").value=s.region;fillChannels(s.freq);renderScan();
  $("power").value=s.power;$("ppower").value=s.pager_power;powerInfo();
  $("key").value=s.key;$("host").value=s.hostname;
  $("mode").innerHTML=s.modes.map((m,i)=>`<option value="${i}">Режим ${i}: ${m.name} (SF${m.sf})</option>`).join("");
  $("mode").value=s.mode;$("cr").value=s.cr;$("wake").value=s.wake_ms;
  shared={freq:s.freq,mode:String(s.mode),cr:String(s.cr),wake:String(s.wake_ms),key:s.key};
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
let shared=null;  // shared radio settings as loaded, to warn before changing them
$("rsave").onclick=async()=>{
 const custom0=!curRegion().channels.length;
 const now={freq:custom0?$("freq").value.trim():$("chan").value,mode:$("mode").value,cr:$("cr").value,wake:$("wake").value,key:$("key").value.trim()};
 if(shared&&(now.freq!==shared.freq||now.mode!==shared.mode||now.cr!==shared.cr||now.wake!==shared.wake||now.key!==shared.key)&&
  !confirm("Меняются общие настройки радио (частота, режим, кодирование, пробуждение или ключ). Пейджеры перестанут принимать сообщения, пока их не перевыпустишь в разделе \"Выпуск пейджера\". Сохранить?"))return;
 const custom=!curRegion().channels.length;
 const [r,j]=await post("/api/settings",{region:$("region").value,freq:custom?$("freq").value.trim():$("chan").value,
  mode:+$("mode").value,cr:+$("cr").value,wake_ms:+$("wake").value,power:+$("power").value,pager_power:+$("ppower").value,key:$("key").value.trim()});
 if(r.ok){$("mode").innerHTML="";load()}  // reload the snapshot (and a generated key)
 msg("rmsg",r,j,"Сохранено. Перевыпусти прошивку пейджеров (раздел \"Выпуск пейджера\").");
};
$("bsave").onclick=async()=>{
 const b={base_name:$("bname").value.trim(),hostname:$("host").value.trim(),timezone:$("tz").value,oled_off_min:+$("oledoff").value};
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
 const b={mqtt_host:$("mhost").value.trim(),mqtt_port:+($("mport").value||1883),mqtt_user:$("muser").value.trim(),mqtt_topic:$("mtopic").value.trim(),ha_discovery:$("mha").checked};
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
 body.keep_identity=$("keepid").checked;
 const [r,j]=await post("/api/import",body);msg("xmsg",r,j,"Импортировано, база перезагружается.");
};
// Build stamp "20261219-103000" (UTC) as "19.12.2026 10:30 UTC".
function stampText(v){const m=/^(\d{4})(\d\d)(\d\d)-(\d\d)(\d\d)/.exec(v||"");return m?`${m[3]}.${m[2]}.${m[1]} ${m[4]}:${m[5]} UTC`:v}
// Base firmware update. XMLHttpRequest, not fetch, for the upload progress.
$("ota").onchange=async()=>{
 const f=$("ota").files[0];$("ota").value="";if(!f)return;
 const say=(c,t)=>{$("umsg").className=c;$("umsg").textContent=t};
 // The same rule as the base's: from the home network, by IP or by name.local.
 const h=location.hostname;
 if(h==="192.168.4.1"){say("err","Через точку доступа обновлять нельзя: открой страницу из домашней сети.");return}
 if(!/^\d+\.\d+\.\d+\.\d+$/.test(h)&&h.includes(".")&&!h.endsWith(".local")){say("err","Открой страницу по IP базы или по имени .local, тогда обновление разрешено.");return}
 if(!confirm("Записать в базу прошивку "+f.name+"? После записи база перезагрузится."))return;
 let before;try{before=await get("/api/status")}catch(e){say("err","База не отвечает");return}
 if(before.error){say("err",before.error);return}
 const x=new XMLHttpRequest();x.open("POST","/api/update");
 for(const [k,v] of Object.entries(hdr()))x.setRequestHeader(k,v);
 x.setRequestHeader("X-Update","1");
 x.upload.onprogress=e=>{if(e.lengthComputable)say("note",e.loaded<e.total?`Загрузка ${Math.floor(100*e.loaded/e.total)}%`:"Проверяю прошивку...")};
 x.onerror=()=>say("err","Связь с базой оборвалась");
 x.onload=async()=>{
  let j={};try{j=JSON.parse(x.responseText)}catch(e){}
  if(x.status!==200){say("err",j.error||x.status);return}
  say("note","Прошивка записана, база перезагружается...");
  // The base keeps the new firmware after a minute of running with WiFi;
  // a reset before that brings the old one back, so wait for the confirmation.
  const t0=Date.now();let seen=false;
  while(Date.now()-t0<180000){
   await new Promise(r=>setTimeout(r,3000));
   const ac=new AbortController(),tm=setTimeout(()=>ac.abort(),2500);
   let s;try{s=await (await fetch("/api/status",{headers:hdr(),signal:ac.signal})).json()}catch(e){continue}finally{clearTimeout(tm)}
   if(!s.firmware_built)continue;
   seen=true;
   if(s.firmware_built===before.firmware_built){say("err",`База на связи, но со старой прошивкой (${stampText(s.firmware_built)}): либо файл тот же, либо новая прошивка не запустилась и база вернулась к прежней.`);loadFw();return}
   if(s.firmware_on_trial){say("note","Новая прошивка запущена и работает на пробу: минута с подключённым Wi-Fi, и база её оставит...");continue}
   say("ok",`Готово: база работает на прошивке от ${stampText(s.firmware_built)}.`);loadFw();return;
  }
  say("err",seen?"База отвечает, но новая прошивка всё ещё на пробе: смотри лог базы (serial).":"База не ответила за 3 минуты. Посмотри на её экран.");
 };
 const fd=new FormData();fd.append("firmware",f);x.send(fd);
};
// Known I2C addresses on this base.
const i2cNames={0x3C:"экран базы (OLED)",0x68:"часы DS3231",0x57:"память EEPROM на модуле часов",0x76:"датчик BME280/BMP280",0x77:"датчик BME280/BMP280"};
async function loadFw(){
 const s=await get("/api/status");if(s.error)return;
 const e=s.sensor||{},r=s.rtc||{};
 $("i2cdev").textContent=(e.type&&e.type!=="none"?`Датчик: ${e.type} на шине ${e.bus}, адрес 0x${e.addr.toString(16)}`+(e.temp_c!=null?`, ${e.temp_c} °C`:""):"Датчик: не найден")+". "+
  (r.present?`Часы: DS3231 на шине ${r.bus}`+(r.lost_power?", батарейка села: время берётся по NTP или с браузера и снова записывается в часы":", время идёт"):"Часы: не найдены")+".";
 $("i2cr").innerHTML=(s.i2c||[]).map(x=>`<tr><td>${esc(x.bus)}</td><td>0x${x.addr.toString(16).padStart(2,"0")}</td><td>${i2cNames[x.addr]||"неизвестное устройство"}</td></tr>`).join("")||'<tr><td colspan="3">ничего не ответило</td></tr>';
 $("fwinfo").textContent=`Прошивка базы собрана ${stampText(s.firmware_built)}. Прошивка пейджера: ${s.pager_firmware_bytes?Math.round(s.pager_firmware_bytes/1024)+" КБ":"не встроена"}.`+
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
 vis("chan",!custom);vis("freq",custom);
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
 for(const id of ["power","ppower"]){$(id).min=-9;$(id).max=max;if(+$(id).value>max)$(id).value=max}
 let t=c?`Канал ${c.freq} МГц: мощность до ${c.max_dbm} дБм`+(c.duty_pct?`, не больше ${c.duty_pct}% времени в эфире`:"")+".":"Мощность от -9 до 22 дБм.";
 // With ~1-2 s preambles one message is 1-12 s on air; 0.1 % is 3.6 s an hour.
 if(c&&c.duty_pct&&c.duty_pct<10)t+=` Внимание: с длинной преамбулой пейджера на ${c.duty_pct}% помещается лишь несколько сообщений в час`+(+$("mode").value>=2?", на дальних режимах почти ни одного":"")+"."+(r.channels.some(x=>x.duty_pct>=10||!x.duty_pct)?" Для активной работы выбери канал с бо́льшим лимитом"+(r.channels.some(x=>x.freq==="869.525")?" (869.525 МГц, 10%)":"")+".":"");
 $("chinfo").textContent=t;
}
$("region").onchange=()=>{pickedFreq="";fillChannels("");renderScan()};
$("chan").onchange=powerInfo;
$("mode").addEventListener("change",powerInfo);

let scanTimer=null,lastScan=null;
const regionName=id=>(regionsData.find(r=>r.id===id)||{name:id}).name;
// A channel the scan found can be picked only if the region now selected has it.
const pickable=f=>{const r=curRegion();return !r.channels.length||r.channels.some(c=>c.freq===f)};
function renderScan(){
 const s=lastScan;if(!s)return;
 const other=s.region&&s.region!==$("region").value;
 $("scanst").textContent=({idle:"",queued:"Ждём, пока база освободится...",running:`Сканирую ${s.progress+1} из ${s.total} (${regionName(s.region)})...`,done:`Готово (${regionName(s.region)}). Вверху самые тихие частоты (до 12).`}[s.state]||"")+
  (other&&s.state!="idle"?` Сейчас выбран другой регион: каналы не из него выбрать нельзя, просканируй ещё раз.`:"");
 if(!s.results||!s.results.length){$("scant").hidden=true;return}
 $("scant").hidden=false;
 // Quietest first: least LoRa activity, then lowest average noise.
 const top=[...s.results].sort((a,b)=>a.lora_pct-b.lora_pct||a.rssi_avg-b.rssi_avg).slice(0,12);
 $("scanr").innerHTML=top.map(x=>`<tr${x.freq===pickedFreq?' class="picked"':""}><td>${x.freq}</td>`+
  `<td>${x.rssi_avg} dBm</td><td>${x.rssi_max} dBm</td><td>${x.lora_pct}%</td>`+
  `<td>${pickable(x.freq)?`<button class="sec" type="button" data-freq="${x.freq}">${x.freq===pickedFreq?"выбрано":"выбрать"}</button>`:"не в регионе"}</td></tr>`).join("");
}
async function pollScan(){
 const s=await get("/api/scan");if(s.error)return;
 lastScan=s;renderScan();
 if(s.state=="queued"||s.state=="running")scanTimer=setTimeout(pollScan,1000);
}
// The chosen frequency goes into the field at the top of the section; it takes
// effect after "Сохранить радио".
let pickedFreq="";
$("scanr").onclick=e=>{
 const b=e.target.closest("button[data-freq]");if(!b)return;
 const f=b.dataset.freq,r=curRegion();let field;
 if(r.channels.length){field=$("chan");field.value=f;powerInfo()}
 else{field=$("freq");field.value=f}
 pickedFreq=f;renderScan();
 $("scanst").textContent=`Выбрано ${f} МГц. Чтобы применить, нажми "Сохранить радио".`;
 field.scrollIntoView({block:"center",behavior:"smooth"});field.classList.add("flash");setTimeout(()=>field.classList.remove("flash"),1500);
};
$("scan").onclick=async()=>{const [r,j]=await post("/api/scan",{region:$("region").value});if(!r.ok){$("scanst").textContent=j.error;return}clearTimeout(scanTimer);pollScan()};
load();loadTime();loadFw();pollScan();setInterval(load,5000);setInterval(loadTime,5000);
</script></body></html>)HTML";

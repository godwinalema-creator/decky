// Decky phone app, served by the Pocket at http://decky.local
// Look: instrument-panel HUD in the Pocket's LCD language. Line frames with corner brackets, monospace labels,
// white lines on black, OLED blue only for live/lit things. Dot-matrix timer + live mirror of the device.
#pragma once
const char WEBAPP[] PROGMEM = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="apple-mobile-web-app-capable" content="yes"><meta name="mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black"><meta name="theme-color" content="#000000">
<link rel="manifest" href="/manifest.json"><title>Decky</title>
<style>
:root{--ink:#eceeef;--dim:#7c8286;--line:rgba(236,238,239,.26);--lit:#8fd8ff;--mono:ui-monospace,"SF Mono",Menlo,monospace}
*{box-sizing:border-box;margin:0;-webkit-tap-highlight-color:transparent}
html,body{background:#000;color:var(--ink);overflow-x:hidden}
body{font:400 13px/1.45 var(--mono);padding:calc(env(safe-area-inset-top) + 12px) 12px 36px;max-width:560px;margin:0 auto;
 background-image:repeating-linear-gradient(0deg,rgba(255,255,255,.025) 0 1px,transparent 1px 3px)}
.num{font-variant-numeric:tabular-nums}
.lb{font-size:10.5px;letter-spacing:.08em;color:var(--dim);text-transform:uppercase}
.p{position:relative;border:1px solid var(--line);padding:12px;margin-top:10px}
.p:before{content:"";position:absolute;inset:-1px;pointer-events:none;background:
 linear-gradient(var(--ink),var(--ink)) 0 0/9px 1px,linear-gradient(var(--ink),var(--ink)) 0 0/1px 9px,
 linear-gradient(var(--ink),var(--ink)) 100% 0/9px 1px,linear-gradient(var(--ink),var(--ink)) 100% 0/1px 9px,
 linear-gradient(var(--ink),var(--ink)) 0 100%/9px 1px,linear-gradient(var(--ink),var(--ink)) 0 100%/1px 9px,
 linear-gradient(var(--ink),var(--ink)) 100% 100%/9px 1px,linear-gradient(var(--ink),var(--ink)) 100% 100%/1px 9px;background-repeat:no-repeat}
.ph{display:flex;justify-content:space-between;align-items:baseline;margin-bottom:10px}
.ph h2{font-size:12px;font-weight:600;letter-spacing:.06em;text-transform:uppercase}
.two{display:grid;grid-template-columns:1fr 1fr;gap:10px}.two>.p{margin-top:0}
.big{font-size:34px;font-weight:300;letter-spacing:-.02em;line-height:1.1}
.live{color:var(--lit)}.dot{display:inline-block;width:6px;height:6px;border-radius:50%;background:var(--lit);margin-right:6px;vertical-align:1px}
.top{display:flex;justify-content:space-between;align-items:center;border:1px solid var(--line);padding:9px 12px}
.top h1{font-size:15px;font-weight:700;letter-spacing:.08em}
.keys{display:grid;grid-template-columns:1fr 1.3fr 1fr;gap:8px;margin-top:12px}
.k{border:1px solid var(--line);background:none;color:var(--ink);font:600 12px var(--mono);letter-spacing:.08em;text-transform:uppercase;padding:13px 0}
.k.on{border-color:var(--lit);color:var(--lit)}.k:active{background:rgba(143,216,255,.12)}
.k:focus-visible,.row:focus-visible{outline:1px solid var(--lit);outline-offset:2px}
.mini{border:1px solid var(--line);background:none;color:var(--lit);font:600 11px var(--mono);padding:6px 9px;letter-spacing:.05em}
#scr,#mirror{display:block;width:100%;height:auto}#mirror{image-rendering:pixelated;border:1px solid rgba(143,216,255,.25)}
#hi{background:none;border:0;color:var(--ink);font:300 26px var(--mono);letter-spacing:-.02em;padding:0;text-align:left}
.row{display:grid;grid-template-columns:76px 1fr 64px auto;gap:10px;align-items:center;width:100%;padding:9px 0;border:0;border-top:1px solid rgba(236,238,239,.1);background:none;color:var(--ink);font:inherit;text-align:left}
.row:first-child{border-top:0}
.tk{display:flex;gap:2px;height:14px;align-items:flex-end}.tk i{flex:1;height:100%;background:rgba(236,238,239,.14)}.tk i.on{background:var(--lit)}
.val{text-align:right}
.streak{display:flex;gap:3px;height:34px;align-items:flex-end}.streak i{flex:1;background:rgba(236,238,239,.14);height:30%}.streak i.d1{height:60%;background:#5e94ad}.streak i.d2{height:100%;background:var(--lit)}
.axis{display:flex;justify-content:space-between;margin-top:5px}
.fd{display:flex;gap:10px;padding:8px 0;border-top:1px solid rgba(236,238,239,.1)}.fd:first-child{border-top:0}
.fd .t{flex:1}.fd .tri{color:var(--lit)}
svg{display:block;width:100%;height:auto;overflow:visible}
.tile{background:none;color:var(--ink);text-align:left;font:inherit}
dialog{background:#000;color:var(--ink);border:1px solid var(--line);padding:12px;width:min(92vw,380px)}dialog::backdrop{background:rgba(0,0,0,.75)}
input[type=time]{background:none;color:var(--ink);border:1px solid var(--line);padding:6px 8px;font:600 18px var(--mono)}
#toast{position:fixed;left:50%;bottom:24px;transform:translateX(-50%);background:#000;border:1px solid var(--lit);color:var(--lit);padding:9px 14px;opacity:0;transition:opacity .2s;font-weight:600;letter-spacing:.04em}#toast.on{opacity:1}
@media (prefers-reduced-motion:reduce){*{transition:none!important}}
</style></head><body>
<div class="top"><h1>DECKY</h1><span class="lb num" id="st">LINKING</span></div>

<div class="p"><div class="lb" id="date"></div><button id="hi" onclick="setName()">Hello</button><div style="margin-top:6px;color:var(--dim);font-size:12px" id="sum"></div></div>

<div class="p"><div class="ph"><h2>Focus // timer</h2><span class="lb" id="fstate">READY</span></div>
 <canvas id="scr" width="580" height="130" aria-label="Focus timer"></canvas><div class="keys" id="keys"></div></div>

<div class="p"><div class="ph"><h2>Pocket // live</h2><span class="lb live"><span class="dot"></span>MIRROR</span></div>
 <canvas id="mirror" width="128" height="32" aria-label="What the Pocket shows now"></canvas>
 <div class="keys"><button class="k" data-t="U" data-h="L">Left</button><button class="k" data-t="C" data-h="H">Middle</button><button class="k" data-t="D" data-h="R">Right</button></div>
 <div class="lb" style="margin-top:8px" id="hint">TAP = PRESS // HOLD = HOLD</div></div>

<div class="two" style="margin-top:10px">
 <div class="p"><div class="lb">Focus_today</div><div class="big num" id="nFocus">0</div><div class="lb" id="nRound"></div></div>
 <div class="p"><div class="lb">Level_xp</div><div class="big num" id="nLevel">--</div><div class="lb" id="nTitle"></div></div>
</div>

<div class="p"><div class="ph"><h2>Habits // today</h2><span class="lb">TAP_TO_LOG</span></div><div id="habits"></div></div>

<div class="p"><div class="ph"><h2>Streak // 14_days</h2><span class="lb" id="streakn"></span></div>
 <div class="streak" id="days"></div><div class="axis lb"><span>-13D</span><span>TODAY</span></div></div>

<div class="p"><div class="ph"><h2>Quest // daily</h2><span class="lb">+50_XP</span></div>
 <div style="font-size:15px;margin-bottom:10px" id="qtext"></div><button class="mini" id="qbtn" onclick="quest()">MARK_DONE</button></div>

<div class="p"><div class="ph"><h2>Sales // 3_months</h2><span class="lb" id="stoday"></span></div><div id="sales"><div class="lb">WAITING_FOR_MAC</div></div></div>

<div class="two" style="margin-top:10px">
 <button class="p tile" onclick="openAl()"><div class="lb">Alarm_next</div><div class="big num" id="anext" style="font-size:26px">OFF</div><div class="lb" id="ain">TAP_TO_SET</div></button>
 <button class="p tile" onclick="night()"><div class="lb">Night_stand</div><div class="big" id="nst" style="font-size:26px">OFF</div><div class="lb">DIM_BEDSIDE_CLOCK</div></button>
</div>

<div class="p"><div class="ph"><h2>Activity // feed</h2><span class="lb">TODAY</span></div><div id="feed"></div></div>

<div class="p" style="display:flex;justify-content:space-between;align-items:center"><div><div class="lb">Sys // wifi</div><div id="pinfo"></div></div>
 <button class="mini" onclick="api('buzz').then(()=>toast('BUZZING'))">BUZZ_POCKET</button></div>

<dialog id="dlg"><div class="ph"><h2>Alarms</h2></div><div id="alist"></div><button class="k" style="width:100%;margin-top:12px" onclick="dlg.close()">Done</button></dialog>
<div id="toast" role="status"></div>
<script>
let S=null;const $=i=>document.getElementById(i);
const HAB=[["water","Water",1],["moved","Move",1],["workouts","Workout",1],["pushups","Push-ups",10],["study","Study",25]];
const F={"0":"01110100011001110101110011000101110","1":"00100011000010000100001000010001110","2":"01110100010000100010001000100011111",
"3":"11111000100010000010000011000101110","4":"00010001100101010010111110001000010","5":"11111100001111000001000011000101110",
"6":"00110010001000011110100011000101110","7":"11111000010001000100010000100001000","8":"01110100011000101110100011000101110",
"9":"01110100011000101111000010001001100",":":"00000011000110000000011000110000000"};
function scr(t){const c=$("scr"),x=c.getContext("2d"),cols=t.length*6-1,p=c.width/cols,r=p*.34,oy=(c.height-7*p)/2;x.clearRect(0,0,c.width,c.height);
 for(let k=0;k<t.length;k++){const g=F[t[k]];for(let y=0;y<7;y++)for(let i=0;i<5;i++){x.fillStyle=g[y*5+i]=="1"?"#8fd8ff":"#0f1a20";x.beginPath();x.arc((k*6+i+.5)*p,oy+(y+.5)*p,r,0,7);x.fill()}}}
function toast(t){const e=$("toast");e.textContent=t;e.classList.add("on");clearTimeout(e.t);e.t=setTimeout(()=>e.classList.remove("on"),1400)}
async function api(p,q={}){const r=await fetch("/api/"+p+"?"+new URLSearchParams(q),{method:p=="state"?"GET":"POST"});return r.json()}
const p2=n=>String(n).padStart(2,"0"),mmss=s=>p2(Math.floor(s/60))+":"+p2(s%60);
const ugx=v=>v>=1e6?(v/1e6).toFixed(2)+"M":Math.round(v/1000)+"K";
const time12=(h,m)=>(h%12||12)+":"+p2(m)+(h<12?"AM":"PM");
const ticks=(v,g,n)=>{let h="";for(let i=0;i<n;i++)h+=`<i class="${v>=(i+1)*g/n?"on":""}" style="height:${40+60*i/(n-1)}%"></i>`;return h};
function greet(){const h=+S.time.split(":")[0];return h<5?"Still up":h<12?"Good morning":h<17?"Good afternoon":"Good evening"}
function draw(){
 if(!S)return;const H=S.habits,G=S.goals,f=S.focus,d=S.days||[];
 $("st").textContent=S.time+" // "+(S.mac?"MAC_LINKED":"SOLO");
 $("date").textContent=new Date().toLocaleDateString("en-GB",{weekday:"long",day:"2-digit",month:"long"}).replace(/ /g,"_").toUpperCase();
 $("hi").textContent=greet()+(S.name?", "+S.name:"");
 const parts=[];if(f.done)parts.push(f.done+" focus");if(H.water)parts.push(H.water+" water");if(H.moved)parts.push(H.moved+" moves");
 $("sum").textContent=parts.length?"Today so far: "+parts.join(", ")+".":"Nothing logged yet today. Tap a habit below.";
 scr(mmss(f.remain));$("fstate").textContent=f.state==0?"READY":f.paused?"PAUSED":f.state==1?"FOCUS_R"+(f.round%4+1)+"/4":"BREAK";
 $("keys").innerHTML=f.state==0
  ?`<button class="k" onclick="fmin(-5)">-5 min</button><button class="k on" onclick="act('start')">Start ${f.min}</button><button class="k" onclick="fmin(5)">+5 min</button>`
  :`<button class="k" onclick="act('stop')">Stop</button><button class="k on" onclick="act('${f.paused?"resume":"pause"}')">${f.paused?"Resume":"Pause"}</button><button class="k" onclick="act('skip')">${f.state==1?"Break":"End"}</button>`;
 $("nFocus").textContent=p2(f.done);$("nRound").textContent="ROUND_"+(f.round%4+1)+"_OF_4";
 $("nLevel").textContent=S.level?p2(S.level):"--";$("nTitle").textContent=(S.title||"").toUpperCase();
 $("habits").innerHTML=HAB.map(([k,n,step])=>`<button class="row" onclick="log('${k}')"><span>${n}</span><span class="tk">${ticks(H[k],G[k],12)}</span><span class="val num">${H[k]}/${G[k]}</span><span class="mini">+${step}</span></button>`).join("");
 let run=0;for(let i=d.length-1;i>=0&&d[i]>0;i--)run++;
 $("days").innerHTML=d.map(v=>`<i class="d${v}"></i>`).join("");$("streakn").textContent=run+"_DAY_RUN";
 if(S.quest){$("qtext").textContent=S.quest.text;$("qbtn").textContent=S.quest.done?"DONE // +50":"MARK_DONE";$("qbtn").style.color=S.quest.done?"var(--dim)":""}
 const n=S.time.split(":").map(Number),nm=n[0]*60+n[1];let best=null,bd=1e9;
 S.alarms.forEach(a=>{if(!a.on)return;let x=(a.h*60+a.m-nm+1440)%1440||1440;if(x<bd){bd=x;best=a}});
 $("anext").textContent=best?time12(best.h,best.m):"OFF";$("ain").textContent=best?"IN_"+Math.floor(bd/60)+"H_"+p2(bd%60)+"M":"TAP_TO_SET";
 $("nst").textContent=S.night?"ON":"OFF";$("nst").className="big"+(S.night?" live":"");
 const fd=S.feed||[];$("feed").innerHTML=fd.length?fd.map(x=>`<div class="fd"><span class="tri">&#9650;</span><span class="t">${x.t}</span><span class="lb num">${x.at}</span></div>`).join(""):`<div class="lb">NO_EVENTS_YET</div>`;
 $("pinfo").textContent=S.ssid+" "+S.rssi+"dBm";
 $("hint").textContent=S.locked?"LOCKED // UNLOCK_ON_DEVICE":"TAP = PRESS // HOLD = HOLD";
 if(S.sales)sales(S.sales);
}
function sales(s){
 const pts=[];s.months.forEach(m=>[...m.d].forEach(c=>pts.push(+c)));const W=320,Hh=90,n=pts.length,X=i=>i*W/(n-1),Y=v=>Hh-6-v*(Hh-16)/4;
 const sm=pts.map((_,i)=>{let a=0,w=0;for(let j=-3;j<=3;j++){const q=pts[i+j];if(q!==undefined){const ww=4-Math.abs(j);a+=q*ww;w+=ww}}return a/w});
 let path="M0 "+Y(sm[0]).toFixed(1);for(let i=1;i<n;i++){const x0=X(i-1),x1=X(i),xm=(x0+x1)/2;path+=` C${xm.toFixed(1)} ${Y(sm[i-1]).toFixed(1)} ${xm.toFixed(1)} ${Y(sm[i]).toFixed(1)} ${x1.toFixed(1)} ${Y(sm[i]).toFixed(1)}`}
 let marks="",dots="",off=0;
 s.months.forEach(m=>{marks+=`<line x1="${X(off)}" y1="0" x2="${X(off)}" y2="${Hh}" stroke="rgba(236,238,239,.12)"/><text x="${X(off)+3}" y="9" fill="#7c8286" font-size="8" font-family="Menlo,monospace">${m.n.slice(0,3).toUpperCase()}</text>`;off+=m.d.length});
 pts.forEach((v,i)=>{if(v>=3)dots+=`<circle cx="${X(i)}" cy="${Y(sm[i])}" r="2.6" fill="#000" stroke="#8fd8ff" stroke-width="1.3"/>`});
 const ch=s.mpct?(s.mpct>0?"+":"")+s.mpct+"%_VS_LAST":"";
 $("stoday").textContent="TODAY_"+ugx(s.today);
 $("sales").innerHTML=`<svg viewBox="0 0 ${W} ${Hh}">${marks}<path d="${path}" fill="none" stroke="#eceeef" stroke-width="1.2"/>${dots}</svg>
 <div class="two" style="margin-top:12px"><div><div class="lb">Month_ugx</div><div class="big num">${ugx(s.month)}</div><div class="lb live">${ch}</div></div>
 <div><div class="lb">Year_ugx</div><div class="big num">${ugx(s.year)}</div></div></div>
 ${s.stores.map(x=>`<div class="row" style="grid-template-columns:90px 1fr auto"><span>${x.n}</span><span class="tk">${ticks(x.v,Math.max(s.month,1),16)}</span><span class="num">${ugx(x.v)}</span></div>`).join("")}`;
}
async function setName(){const v=prompt("What should Decky call you?",S&&S.name||"");if(v===null)return;S=await api("name",{n:v.trim().slice(0,23)});draw()}
async function mirror(){if(document.hidden)return;try{const b=new Uint8Array(await (await fetch("/api/screen")).arrayBuffer());if(b.length<512)return;
 const c=$("mirror"),x=c.getContext("2d"),im=x.createImageData(128,32);for(let y=0;y<32;y++)for(let i=0;i<128;i++){const on=b[i+128*(y>>3)]>>(y&7)&1,o=(y*128+i)*4;
 im.data[o]=on?143:2;im.data[o+1]=on?216:8;im.data[o+2]=on?255:11;im.data[o+3]=255}x.putImageData(im,0,0)}catch(e){}}
document.querySelectorAll("[data-t]").forEach(k=>{let t,held;const go=c=>fetch("/api/press?k="+c,{method:"POST"}).then(r=>{if(r.status==423)toast("UNLOCK_THE_POCKET_FIRST");setTimeout(mirror,120)});
 k.addEventListener("pointerdown",e=>{e.preventDefault();held=false;t=setTimeout(()=>{held=true;go(k.dataset.h);navigator.vibrate&&navigator.vibrate(30)},500)});
 k.addEventListener("pointerup",()=>{clearTimeout(t);if(!held)go(k.dataset.t)});k.addEventListener("pointerleave",()=>clearTimeout(t))});
function drawAl(){$("alist").innerHTML=S.alarms.map((a,i)=>`<div class="row" style="grid-template-columns:1fr auto auto"><span class="lb">Alarm_0${i+1}</span><input type="time" value="${p2(a.h)}:${p2(a.m)}" onchange="setAl(${i},this.value,${a.on})"><button class="mini" style="${a.on?"":"color:var(--dim)"}" onclick="setAl(${i},'${a.h}:${a.m}',${a.on?0:1})">${a.on?"ON":"OFF"}</button></div>`).join("")}
function openAl(){drawAl();$("dlg").showModal()}
async function refresh(){try{S=await api("state");draw()}catch(e){$("st").textContent="NO_SIGNAL"}}
const LOGGED={water:"WATER_LOGGED",moved:"MOVE_LOGGED",workouts:"WORKOUT_LOGGED",pushups:"10_PUSHUPS_LOGGED",study:"25_MIN_STUDY_LOGGED"};
async function log(k){S=await api("log",{h:k});draw();toast(LOGGED[k])}
async function act(a){S=await api("focus",{a,min:S.focus.min});draw()}
async function fmin(x){S=await api("focus",{a:"set",min:Math.max(5,Math.min(120,S.focus.min+x))});draw()}
async function setAl(i,v,on){const[h,m]=v.split(":").map(Number);S=await api("alarm",{i,h,m,on});drawAl();draw();toast(on?"ALARM_SET "+time12(h,m):"ALARM_OFF")}
async function night(){S=await api("night",{on:S.night?0:1});draw();toast(S.night?"NIGHT_STAND_ON":"NIGHT_STAND_OFF")}
async function quest(){if(!S.quest||S.quest.done)return;S=await api("quest");draw();toast("QUEST_DONE +50XP")}
refresh();setInterval(refresh,2000);setInterval(mirror,450);
</script></body></html>)HTML";

const char MANIFEST[] PROGMEM = R"J({"name":"Decky","short_name":"Decky","display":"standalone","background_color":"#000000","theme_color":"#000000","start_url":"/"})J";

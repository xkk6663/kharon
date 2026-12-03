
const $=s=>document.querySelector(s);
let lastTouch=0;
function post(o){lastTouch=Date.now();fetch('/api/set',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(o)}).catch(e=>console.warn(e));}
/* 关键：连续输入用节流而不是防抖。防抖会等手停下来才发，表现出来就是
   “调一下、动一下”；这里按固定间隔连续下发，拖动过程中设备也能跟上。 */
const netQ=new Map();
function debounce(o,ms=80){
  const key=Object.keys(o).map(k=>k+':'+(o.pixel??'')).join('|');
  const now=performance.now();
  let e=netQ.get(key);
  if(!e){e={last:0,obj:o,timer:null};netQ.set(key,e);}
  e.obj=o;
  if(e.timer){clearTimeout(e.timer);e.timer=null;}
  const wait=ms-(now-e.last);
  if(wait<=0){post(o);e.last=now;}
  else{e.timer=setTimeout(()=>{post(e.obj);e.last=performance.now();e.timer=null;},wait);}
}
function hex(rgb){return '#'+rgb.map(v=>Math.max(0,Math.min(255,Math.round(v))).toString(16).padStart(2,'0')).join('')}
function unhex(h){return [parseInt(h.slice(1,3),16),parseInt(h.slice(3,5),16),parseInt(h.slice(5,7),16)]}
function hsv2rgb(h,s,v){
  h=((h%1)+1)%1;
  const i=Math.floor(h*6),f=h*6-i,p=v*(1-s),q=v*(1-f*s),t=v*(1-(1-f)*s);
  let r,g,b;
  switch(i%6){case 0:r=v;g=t;b=p;break;case 1:r=q;g=v;b=p;break;case 2:r=p;g=v;b=t;break;
    case 3:r=p;g=q;b=v;break;case 4:r=t;g=p;b=v;break;default:r=v;g=p;b=q;}
  return [r*255,g*255,b*255];
}
function rgb2hsv(rgb){
  const r=rgb[0]/255,g=rgb[1]/255,b=rgb[2]/255,max=Math.max(r,g,b),min=Math.min(r,g,b),d=max-min;
  let h=0,s=max===0?0:d/max,v=max;
  if(d>0){
    if(max===r)h=((g-b)/d+(g<b?6:0))/6;
    else if(max===g)h=((b-r)/d+2)/6;
    else h=((r-g)/d+4)/6;
  }
  return [h,s,v];
}

const model={power:true,bright:100,mode:'static',speed:1200,color:[255,255,255],
  color2:[0,128,255],pixels:Array.from({length:8},()=>({on:true,r:255,g:255,b:255,level:100}))};
let target=-1, dragging=false, lastHue=0, lastWheelCmd=null, localUntil=0;
const wheelEl=$('#wheel'),marker=$('#marker'),hexBig=$('#hexbig'),swatch=$('#swatch');
function activeRGB(){return target<0?model.color:[model.pixels[target].r,model.pixels[target].g,model.pixels[target].b];}
function setWheel(rgb){
  const [h,s]=rgb2hsv(rgb);
  if(s>0.02)lastHue=h;
  /* 圆盘 conic-gradient 从正上方 0° 开始顺时针转，marker 必须用同一套角度，
     否则“鼠标在红区、HEX 却是蓝色”。 */
  marker.style.left=(50+Math.sin(lastHue*Math.PI*2)*s*48)+'%';
  marker.style.top=(50-Math.cos(lastHue*Math.PI*2)*s*48)+'%';
  const hx=hex(rgb).toUpperCase();
  hexBig.textContent=hx;
  const c=hex(rgb);
  swatch.style.background=c;
  swatch.style.boxShadow=`0 0 22px ${c}55,0 8px 26px rgba(0,0,0,.45),inset 0 0 0 1px rgba(255,255,255,.12)`;
}
function syncPixels(){
  model.pixels.forEach((p,i)=>{
    const c=document.querySelector(`.c[data-i="${i}"]`);
    if(c)c.value=hex([p.r,p.g,p.b]);
  });
}
function applyRGB(rgb,force=false){
  const out=rgb.map(v=>Math.round(v));
  if(target<0){
    model.color=out;
    /* 整串调色时设备会把这套颜色铺到 8 颗灯上；本地预览必须同步铺开，
       否则右边 8 个点还停在旧颜色，看起来就是“右边不跟手”。 */
    model.pixels.forEach(p=>{p.r=out[0];p.g=out[1];p.b=out[2];});
    lastWheelCmd={r:out[0],g:out[1],b:out[2]};
  }else{const p=model.pixels[target];p.r=out[0];p.g=out[1];p.b=out[2];
    lastWheelCmd={pixel:target,pr:out[0],pg:out[1],pb:out[2]};
  }
  lastTouch=Date.now();
  localUntil=Date.now()+7000;
  syncPixels();
  $('#color').value=hex(model.color);
  setWheel(out);
  if(lastWheelCmd){if(force)post(lastWheelCmd);else debounce(lastWheelCmd,50);}
}
function pickColor(ev){
  const r=wheelEl.getBoundingClientRect();
  const dx=(ev.clientX-r.left)/r.width*2-1,dy=(ev.clientY-r.top)/r.height*2-1;
  const sat=Math.min(1,Math.hypot(dx,dy));
  /* 0° 在正上方，顺时针增色相，和 CSS conic-gradient 完全对齐。 */
  let hue=Math.atan2(dx,-dy)/(Math.PI*2);hue=((hue%1)+1)%1;
  applyRGB(hsv2rgb(hue,sat,1));
}
function beginPick(e){
  if(e.button!==undefined&&e.button!==0)return;
  e.preventDefault();
  dragging=true;
  try{wheelEl.setPointerCapture(e.pointerId);}catch(err){}
  pickColor(e);
}
wheelEl.addEventListener('pointerdown',beginPick);
/* 监听 window 而不是只监听圆盘：快速拖动、拖出圆盘、指针捕获失败时都不会丢事件。 */
window.addEventListener('pointermove',e=>{if(dragging)pickColor(e);},{passive:false});
const wheelUp=e=>{if(!dragging)return;dragging=false;if(lastWheelCmd)post(lastWheelCmd);localUntil=Date.now()+7000;};
window.addEventListener('pointerup',wheelUp);
window.addEventListener('pointercancel',wheelUp);
window.addEventListener('blur',wheelUp);

const targetsEl=$('#targets');
function selectTarget(t){
  target=t;
  [...targetsEl.children].forEach(b=>b.classList.toggle('on',+b.dataset.t===t));
  setWheel(activeRGB());
}
[{t:-1,label:'整串'}].concat([...Array(8)].map((_,i)=>({t:i,label:'P'+(i+1)}))).forEach(o=>{
  const b=document.createElement('button');b.textContent=o.label;b.dataset.t=o.t;
  b.onclick=()=>selectTarget(o.t);targetsEl.appendChild(b);
});
selectTarget(-1);

const pvEl=$('#pv');
for(let i=0;i<8;i++){const d=document.createElement('i');pvEl.appendChild(d);}
function animatePreview(now){
  const period=Math.max(120,model.speed||1200);
  const globalB=model.power?model.bright/100:0;
  const kids=pvEl.children;
  for(let i=0;i<8;i++){
    const p=model.pixels[i],mode=model.mode;
    let rgb=[p.r,p.g,p.b],k=p.on?p.level/100:0;
    if(mode==='rainbow'){rgb=hsv2rgb((now/period+i/8)%1,1,1);k=1;}
    else if(mode==='breathe'){k*=0.18+0.82*(0.5-0.5*Math.cos(now/period*Math.PI*2));}
    else if(mode==='candle'){k*=0.78+0.22*(0.5-0.5*Math.cos(now/(period*1.7)*Math.PI*2+i));}
    else if(mode==='chase'){
      const head=(now/period*8)%8,d=(i-head+8)%8;
      k*=d<3?[1,0.55,0.28][Math.floor(d)]:0.04;
    }else if(mode==='wave'){k*=0.45+0.55*(0.5-0.5*Math.cos(now/period*Math.PI*2-i/8*Math.PI*2));}
    else if(mode==='sparkle'){
      const n=Math.sin(i*97+Math.floor(now/140)*13)*43758.5453;
      k*=(n-Math.floor(n))>0.72?1:0.12;
    }else if(mode==='gradient'){
      const f=(i/7+now/period)%1;rgb=[0,1,2].map(j=>model.color[j]*(1-f)+model.color2[j]*f);
    }else if(mode==='off'){k=0;}
    const c=rgb.map(v=>Math.max(0,Math.min(255,Math.round(v*globalB*k))));
    kids[i].style.background=`rgb(${c[0]},${c[1]},${c[2]})`;
    kids[i].style.opacity=(k>0.01?1:0.25);
  }
  requestAnimationFrame(animatePreview);
}
requestAnimationFrame(animatePreview);

const grid=$('#pixels');
for(let i=0;i<8;i++){
  const d=document.createElement('div');d.className='cell';d.dataset.i=i;
  d.innerHTML=`<b>P${i+1}</b><div class="mini"><input class="c" type="color" data-i="${i}">
  <input class="l" type="range" min="0" max="100" data-i="${i}"><span class="val lv" data-i="${i}"></span>
  <label style="min-width:auto"><input class="o" type="checkbox" data-i="${i}">亮</label></div>`;
  d.addEventListener('pointerdown',e=>{if(!['INPUT','LABEL'].includes(e.target.tagName))selectTarget(i);});
  grid.appendChild(d);
}
grid.addEventListener('input',e=>{
  const t=e.target,i=+t.dataset.i,p=model.pixels[i];
  if(t.classList.contains('c')){
    const c=unhex(t.value);p.r=c[0];p.g=c[1];p.b=c[2];lastTouch=Date.now();
    if(target===i)setWheel(c);
    debounce({pixel:i,pr:c[0],pg:c[1],pb:c[2]},60);
  }
  if(t.classList.contains('l')){
    p.level=+t.value;lastTouch=Date.now();
    document.querySelector(`.lv[data-i="${i}"]`).textContent=t.value+'%';
    debounce({pixel:i,plevel:+t.value},60);
  }
});
grid.addEventListener('change',e=>{
  const t=e.target;if(t.classList.contains('o')){model.pixels[+t.dataset.i].on=t.checked;post({pixel:+t.dataset.i,pon:t.checked});}
});

$('#power').onchange=e=>{model.power=e.target.checked;post({power:e.target.checked});};
$('#bright').oninput=e=>{model.bright=+e.target.value;$('#vbright').textContent=e.target.value+'%';lastTouch=Date.now();debounce({bright:+e.target.value},60)};
$('#mode').onchange=e=>{model.mode=e.target.value;post({mode:e.target.value});};
$('#speed').oninput=e=>{model.speed=+e.target.value;$('#vspeed').textContent=e.target.value+'ms';lastTouch=Date.now();debounce({speed:+e.target.value},60)};
$('#color').oninput=e=>{const c=unhex(e.target.value);target=-1;selectTarget(-1);applyRGB(c)};
$('#presets').addEventListener('click',e=>{
  const p=e.target.dataset.p;if(!p)return;
  lastTouch=Date.now();
  /* “全关”不再是一种模式，直接关总开关；模式保持用户当前选择。 */
  if(p==='off'){model.power=false;$('#power').checked=false;post({power:false});return;}
  post({preset:p});
});
$('#led48').onchange=e=>post({led48:e.target.value});
$('#c48').onchange=e=>{const c=unhex(e.target.value);post({r48:c[0],g48:c[1],b48:c[2]})};
$('#b48').oninput=e=>{$('#v48').textContent=e.target.value+'%';lastTouch=Date.now();debounce({bright48:+e.target.value},60)};
$('#pwbtn').onclick=async()=>{
  const msg=$('#pwmsg');msg.textContent='修改中…';msg.style.color='#8b949e';
  try{
    const r=await fetch('/api/passwd',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({old:$('#pwold').value,new:$('#pwnew').value})});
    const j=await r.json();
    if(r.ok&&j.ok){msg.textContent='已修改，其他设备已下线';msg.style.color='#3fb950';$('#pwold').value='';$('#pwnew').value='';}
    else{msg.textContent='失败：'+(j.error||r.status);msg.style.color='#f85149';}
  }catch(e){msg.textContent='请求失败';msg.style.color='#f85149';}
};

function render(s){
  $('#conn').textContent=s._console_connected?'控制台在线':'控制台离线';
  $('#conn').className='badge '+(s._console_connected?'ok':'bad');
  $('#meta').textContent=s.dev?` · ${s.dev} · v${s.ver||'?'} · RSSI ${s.rssi??'?'} · ${s.online?'设备在线':'设备离线'}`:'';
  const L=s.led||{};
  if((!document.activeElement||Date.now()-lastTouch>4000)&&Date.now()>localUntil&&!dragging){
    if(typeof L.power==='boolean')model.power=L.power;
    if(typeof L.bright==='number')model.bright=L.bright;
    if(L.mode)model.mode=L.mode;
    const sp=L.speed??L.speed_ms;
    if(typeof sp==='number')model.speed=sp;
    if(Array.isArray(L.color))model.color=L.color;
    if(Array.isArray(L.color2))model.color2=L.color2;
    (L.pixels||[]).forEach((p,i)=>{if(model.pixels[i])Object.assign(model.pixels[i],p);});
    if(!dragging)setWheel(activeRGB());
    if(typeof L.power==='boolean')$('#power').checked=L.power;
    if(typeof L.bright==='number'){$('#bright').value=L.bright;$('#vbright').textContent=L.bright+'%';}
    if(L.mode)$('#mode').value=L.mode;
    const speed=L.speed??L.speed_ms;
    if(typeof speed==='number'){$('#speed').value=speed;$('#vspeed').textContent=speed+'ms';}
    if(Array.isArray(L.color))$('#color').value=hex(L.color);
    const d48=L.led48||{};
    if(d48.mode)$('#led48').value=d48.mode;
    if(typeof d48.r==='number')$('#c48').value=hex([d48.r,d48.g,d48.b]);
    if(typeof d48.bright==='number'){$('#b48').value=d48.bright;$('#v48').textContent=d48.bright+'%';}
    (L.pixels||[]).forEach((p,i)=>{
      const c=document.querySelector(`.c[data-i="${i}"]`);if(c&&!c.matches(':focus'))c.value=hex([p.r,p.g,p.b]);
      const l=document.querySelector(`.l[data-i="${i}"]`);if(l&&!l.matches(':active'))l.value=p.level;
      document.querySelector(`.lv[data-i="${i}"]`).textContent=p.level+'%';
      const o=document.querySelector(`.o[data-i="${i}"]`);if(o)o.checked=!!p.on;
    });
  }
  $('#raw').textContent=JSON.stringify(s,null,2);
}
async function tick(){try{const r=await fetch('/api/state');render(await r.json())}catch(e){}}
setInterval(tick,2000);tick();

/* ------------------------------ 公网运维 RPC ------------------------------ */
const opsOut=$('#opsout'),opsMsg=$('#opsmsg'),opsBadge=$('#opsbadge');
let opsUnlocked=false;
function opsStatus(text,bad=false){opsMsg.textContent=text;opsMsg.style.color=bad?'#f85149':'#8b949e';}
function opsTable(heads,rows,pick){
  opsOut.innerHTML='';
  if(!rows||!rows.length){opsOut.innerHTML='<span class="pvcap">没有数据</span>';return;}
  const t=document.createElement('table');
  const th=document.createElement('tr');
  heads.forEach(h=>{const c=document.createElement('td');c.innerHTML='<b>'+h+'</b>';th.appendChild(c);});
  t.appendChild(th);
  rows.forEach(r=>{
    const tr=document.createElement('tr');
    r.forEach((v,i)=>{const c=document.createElement('td');c.textContent=v==null?'-':String(v);tr.appendChild(c);});
    if(pick)tr.onclick=()=>pick(r);
    t.appendChild(tr);
  });
  opsOut.appendChild(t);
}
function opsShow(j){
  const d=j&&j.data;
  if(d&&Array.isArray(d.aps)){opsTable(['SSID','RSSI','信道','加密'],[],null);
    opsTable(['SSID','RSSI','信道','加密'],d.aps.map(a=>[a.ssid,a.rssi,a.ch,a.sec]),r=>{$('#opssid').value=r[0];opsStatus('已填入 '+r[0]);});return;}
  if(d&&Array.isArray(d.saved)){opsTable(['SSID','有密码','当前'],d.saved.map(s=>[s.ssid,s.sec?'是':'否',s.current?'是':'']),r=>{$('#opssid').value=r[0];opsStatus('已填入 '+r[0]);});return;}
  if(d&&Array.isArray(d.clients)){opsTable(['MAC','在线秒数'],d.clients.map(c=>[c.mac,c.sec]));return;}
  opsOut.innerHTML='';const pre=document.createElement('pre');pre.textContent=JSON.stringify(d||j,null,2);opsOut.appendChild(pre);
}
async function opsCall(op,args){
  opsStatus('执行中… '+op);
  try{
    const r=await fetch('/api/ops',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({op:op,args:args||{}})});
    const j=await r.json();
    if(!r.ok||j.ok===false){opsStatus((j.error||j.err||('HTTP '+r.status)),true);opsShow(j);return;}
    opsStatus('完成 · '+(j.ts!=null?('设备 uptime '+j.ts+'s'):''));opsShow(j);
  }catch(e){opsStatus('请求失败：'+e,true);}
}
document.querySelectorAll('[data-op]').forEach(b=>b.onclick=()=>{
  const op=b.dataset.op;
  if(op==='ota.revert'&&!confirm('确定让设备下次启动切到备用槽？'))return;
  opsCall(op,{});
});
$('#opsconnect').onclick=()=>{
  const ssid=$('#opssid').value.trim();if(!ssid){opsStatus('先填 SSID',true);return;}
  const args={ssid:ssid};if($('#opspsk').value)args.psk=$('#opspsk').value;
  opsCall('wifi.connect',args);
};
$('#opsforget').onclick=()=>{
  const ssid=$('#opssid').value.trim();if(!ssid){opsStatus('先填 SSID',true);return;}
  if(confirm('从设备里删除 '+ssid+' 的凭据？'))opsCall('wifi.forget',{ssid:ssid});
};
$('#opsaudit').onclick=async()=>{
  try{
    const r=await fetch('/api/audit');const j=await r.json();
    if(!r.ok){opsStatus(j.error||'需要运维解锁',true);return;}
    const pre=document.createElement('pre');
    pre.textContent=(j.lines||[]).map(x=>JSON.stringify(x)).join('\n')||'（暂无审计记录）';
    opsOut.innerHTML='';opsOut.appendChild(pre);opsStatus('审计日志 '+((j.lines||[]).length)+' 条');
  }catch(e){opsStatus('读取失败：'+e,true);}
};
async function opsCaps(){
  try{
    const r=await fetch('/api/ops/caps');const j=await r.json();
    opsUnlocked=!!j.unlocked;
    opsBadge.textContent=opsUnlocked?'运维已解锁':'只读';
    opsBadge.className='opsbadge '+(opsUnlocked?'ok':'');
    opsBadge.title=j.token_configured?'':'服务器未配置 KHARON_OPS_TOKEN';
  }catch(e){}
}
$('#opsunlockbtn').onclick=async()=>{
  const token=$('#opstoken').value;if(!token){opsStatus('先填运维令牌',true);return;}
  try{
    const r=await fetch('/api/ops/unlock',{method:'POST',headers:{'Content-Type':'application/json'},
      body:JSON.stringify({token:token})});
    const j=await r.json();
    if(!r.ok){opsStatus(j.error||'解锁失败',true);return;}
    $('#opstoken').value='';opsStatus('已解锁，危险操作 1 小时内可用');
    await opsCaps();
  }catch(e){opsStatus('解锁失败：'+e,true);}
};
opsCaps();

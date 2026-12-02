(function () {
  'use strict';

  const bridge = window.KharonNative || null;
  const W = 360;
  const wheel = document.getElementById('wheel');
  const wctx = wheel.getContext('2d');
  const state = {
    light: null,
    mqtt: false,
    ble: { state: 'idle', connected: false, devices: [] },
    pages: {
      pc: { sources: {}, online: {}, history: [], historyKey: null, selected: null },
      vps: { sources: {}, online: {}, history: [], historyKey: null, selected: null }
    }
  };
  let currentRgb = { r: 255, g: 14, b: 212 };
  let marker = { x: W / 2, y: W / 2 };
  let pending = null;
  let pendingTimer = null;
  let wheelReady = false;
  let demoStarted = false;
  let pcConfirm = null;

  function $(id) { return document.getElementById(id); }

  function toast(text) {
    let el = document.querySelector('.toast');
    if (!el) {
      el = document.createElement('div');
      el.className = 'toast';
      document.body.appendChild(el);
    }
    el.textContent = text;
    el.classList.add('show');
    clearTimeout(el._timer);
    el._timer = setTimeout(() => el.classList.remove('show'), 1600);
  }

  function rgbHex(rgb) {
    const h = (n) => n.toString(16).padStart(2, '0');
    return '#' + h(rgb.r) + h(rgb.g) + h(rgb.b);
  }

  function hexRgb(hex) {
    const m = /^#?([0-9a-f]{6})$/i.exec(String(hex || ''));
    if (!m) return { r: 255, g: 14, b: 212 };
    return {
      r: parseInt(m[1].slice(0, 2), 16),
      g: parseInt(m[1].slice(2, 4), 16),
      b: parseInt(m[1].slice(4, 6), 16)
    };
  }

  function hsvRgb(h, s, v) {
    const i = Math.floor(h * 6);
    const f = h * 6 - i;
    const p = v * (1 - s);
    const q = v * (1 - f * s);
    const t = v * (1 - (1 - f) * s);
    let r = 0, g = 0, b = 0;
    switch (i % 6) {
      case 0: r = v; g = t; b = p; break;
      case 1: r = q; g = v; b = p; break;
      case 2: r = p; g = v; b = t; break;
      case 3: r = p; g = q; b = v; break;
      case 4: r = t; g = p; b = v; break;
      case 5: r = v; g = p; b = q; break;
    }
    return { r: Math.round(r * 255), g: Math.round(g * 255), b: Math.round(b * 255) };
  }

  function rgbHsv(rgb) {
    const r = rgb.r / 255, g = rgb.g / 255, b = rgb.b / 255;
    const max = Math.max(r, g, b), min = Math.min(r, g, b);
    let h = 0;
    const d = max - min;
    if (d > 0) {
      if (max === r) h = ((g - b) / d) % 6;
      else if (max === g) h = (b - r) / d + 2;
      else h = (r - g) / d + 4;
      h /= 6;
      if (h < 0) h += 1;
    }
    return { h, s: max === 0 ? 0 : d / max, v: max };
  }

  function buildWheel() {
    const img = wctx.createImageData(W, W);
    const c = W / 2;
    const rad = c - 1;
    for (let y = 0; y < W; y++) {
      for (let x = 0; x < W; x++) {
        const dx = x + 0.5 - c, dy = y + 0.5 - c;
        const rr = Math.hypot(dx, dy);
        if (rr > rad) continue;
        const hue = ((Math.atan2(-dy, dx) * 180 / Math.PI + 360) % 360) / 360;
        const sat = Math.min(1, rr / rad);
        const rgb = hsvRgb(hue, sat, 1);
        const idx = (y * W + x) * 4;
        img.data[idx] = rgb.r;
        img.data[idx + 1] = rgb.g;
        img.data[idx + 2] = rgb.b;
        img.data[idx + 3] = rr > rad - 1 ? Math.round(255 * (rad - rr)) : 255;
      }
    }
    wheelReady = true;
    window._wheelImage = img;
  }

  function drawWheel() {
    wctx.clearRect(0, 0, W, W);
    if (wheelReady) wctx.putImageData(window._wheelImage, 0, 0);
    wctx.beginPath();
    wctx.arc(marker.x, marker.y, 8, 0, Math.PI * 2);
    wctx.strokeStyle = '#ffffff';
    wctx.lineWidth = 2;
    wctx.stroke();
  }

  function setColor(rgb, point) {
    currentRgb = rgb;
    const hex = rgbHex(rgb);
    $('swatch').style.background = hex;
    $('hex').textContent = hex;
    if (point) {
      marker = point;
    } else {
      const hsv = rgbHsv(rgb);
      const ang = hsv.h * Math.PI * 2;
      marker = {
        x: W / 2 + hsv.s * (W / 2 - 2) * Math.cos(ang),
        y: W / 2 - hsv.s * (W / 2 - 2) * Math.sin(ang)
      };
    }
    drawWheel();
  }

  function queueCmd(cmd) {
    pending = Object.assign(pending || {}, cmd);
    if (pendingTimer) return;
    pendingTimer = setTimeout(() => {
      pendingTimer = null;
      const payload = pending;
      pending = null;
      if (!bridge) {
        toast('演示模式：命令未发送');
        return;
      }
      bridge.publishLight(JSON.stringify(payload));
    }, 120);
  }

  wheel.addEventListener('pointerdown', (e) => {
    wheel.setPointerCapture(e.pointerId);
    pickWheel(e);
  });
  wheel.addEventListener('pointermove', (e) => {
    if (e.pressure || e.buttons) pickWheel(e);
  });

  function pickWheel(e) {
    const rect = wheel.getBoundingClientRect();
    const x = (e.clientX - rect.left) * W / rect.width;
    const y = (e.clientY - rect.top) * W / rect.height;
    const dx = x - W / 2, dy = y - W / 2;
    const rr = Math.hypot(dx, dy);
    if (rr > W / 2) return;
    const hue = ((Math.atan2(-dy, dx) * 180 / Math.PI + 360) % 360) / 360;
    const sat = Math.min(1, rr / (W / 2));
    const rgb = hsvRgb(hue, sat, 1);
    setColor(rgb, { x, y });
    queueCmd({ hex: rgbHex(rgb) });
  }

  function buildPresets() {
    const items = [
      ['暖光', 'warm'], ['日落', 'sunset'], ['海洋', 'ocean'], ['森林', 'forest'],
      ['派对', 'party'], ['阅读', 'reading'], ['夜空', 'night'], ['全关', 'off']
    ];
    const box = $('presets');
    items.forEach(([label, name]) => {
      const b = document.createElement('button');
      b.textContent = label;
      b.addEventListener('click', () => send({ preset: name }));
      box.appendChild(b);
    });
  }

  function buildPixels() {
    const box = $('pixels');
    for (let i = 0; i < 8; i++) {
      const b = document.createElement('button');
      b.textContent = 'P' + (i + 1);
      b.addEventListener('click', () => send({
        pixel: i, r: currentRgb.r, g: currentRgb.g, b: currentRgb.b,
        level: Number($('bright').value)
      }));
      box.appendChild(b);
    }
  }

  function send(cmd) {
    if (!bridge) {
      toast('演示模式：命令未发送');
      return;
    }
    bridge.publishLight(JSON.stringify(cmd));
  }

  function renderLight(light) {
    state.light = light;
    const led = light.led || {};
    const online = !!light.online;
    $('device').textContent = '设备 ' + (light.dev || '') + ' · ' +
      (online ? '在线' : '离线') + ' · v' + (light.ver || '?') +
      (light.rssi ? ' · RSSI ' + light.rssi : '');
    $('device').style.color = online ? 'var(--green)' : 'var(--red)';
    if (typeof led.power !== 'undefined') $('power').checked = !!led.power;
    if (typeof led.bright !== 'undefined') {
      $('bright').value = led.bright;
      $('brightVal').textContent = led.bright + '%';
    }
    if (Array.isArray(led.color) && led.color.length >= 3) {
      setColor({ r: +led.color[0], g: +led.color[1], b: +led.color[2] });
    }
    const pixels = led.pixels || [];
    const buttons = $('pixels').children;
    for (let i = 0; i < buttons.length; i++) {
      const px = pixels[i];
      if (px && px.on) {
        buttons[i].style.background = rgbHex({ r: px.r || 0, g: px.g || 0, b: px.b || 0 });
        buttons[i].style.color = '#fff';
      } else {
        buttons[i].style.background = 'var(--card2)';
        buttons[i].style.color = 'var(--muted)';
      }
    }
    if (led.led48) {
      $('led48').textContent = 'IO48 ' + (led.led48.mode || '-') + ' · ' + (led.led48.bright || 0) + '%';
    }
  }

  function b64Frame(b64) {
    try {
      const raw = atob(b64);
      const bytes = new Uint8Array(raw.length);
      for (let i = 0; i < raw.length; i++) bytes[i] = raw.charCodeAt(i);
      if (bytes.length !== 96 || bytes[0] !== 0xA5) return null;
      const u16 = (o) => bytes[o] | (bytes[o + 1] << 8);
      const u32 = (o) => (bytes[o] | (bytes[o + 1] << 8) | (bytes[o + 2] << 16) | (bytes[o + 3] << 24)) >>> 0;
      const ncore = Math.max(1, Math.min(8, bytes[9]));
      const cores = [];
      for (let i = 0; i < ncore; i++) cores.push(bytes[10 + i]);
      const logical = bytes[76] || ncore;
      const physical = bytes[77] || ncore;
      const ndisk = bytes[30];
      const disks = [];
      for (let i = 0; i < Math.min(4, ndisk); i++) {
        disks.push({ free_mb: u32(31 + i * 4), total_mb: u32(47 + i * 4) });
      }
      let name = '';
      for (let i = 0; i < 12; i++) {
        const c = bytes[64 + i];
        if (!c) break;
        name += String.fromCharCode(c);
      }
      return {
        seq: u16(2), uptime: u32(4), cpu: bytes[8], ncore, cores, logical, physical,
        mem_used_kb: u32(18), mem_total_kb: u32(22), swap_kb: u32(26),
        disks, top1: bytes[63], top1_name: name
      };
    } catch (e) {
      return null;
    }
  }

  function ingest(role, source, host, data) {
    const page = state.pages[role];
    if (!page) return;
    page.sources[source] = { ts: Date.now(), host: host || '-', data };
    if (source === 'demo') page.sources.demo = page.sources[source];
  }

  function fresh(source, seconds) {
    return source && (Date.now() - source.ts) <= seconds * 1000;
  }

  function choose(page) {
    if (fresh(page.sources.mqtt, 5)) return 'mqtt';
    if (fresh(page.sources.demo, 3)) return 'demo';
    return page.selected;
  }

  function sourceLabel(src) {
    return { mqtt: 'MQTT', demo: '演示' }[src] || src || '-';
  }

  function renderMonitor(role) {
    const page = state.pages[role];
    const src = choose(page);
    const prefix = role === 'pc' ? 'pc' : 'cloud';
    const badge = $(prefix + 'Badge');
    const hostEl = $(prefix + 'Host');
    const lastEl = $(prefix + 'Last');
    const cpuEl = $(prefix + 'Cpu');
    const hintEl = $(prefix + 'Hint');
    const memEl = $(prefix + 'Mem');
    const memBar = $(prefix + 'MemBar');
    const disksEl = $(prefix + 'Disks');
    const topEl = $(prefix + 'Top');
    if (!src || !page.sources[src]) {
      badge.textContent = '离线';
      badge.className = 'badge bad';
      hostEl.textContent = '-';
      lastEl.textContent = '最后 从未';
      cpuEl.textContent = '--';
      hintEl.textContent = '无 MQTT 帧';
      memEl.textContent = '--';
      memBar.style.width = '0';
      disksEl.innerHTML = '<div class="hint">无数据</div>';
      topEl.textContent = 'Top1 -';
      drawChart(prefix + 'Chart', []);
      drawCores(prefix + 'Cores', []);
      return;
    }
    if (src !== page.selected) {
      page.selected = src;
      page.history = [];
      page.historyKey = null;
    }
    const entry = page.sources[src];
    const data = entry.data;
    const ts = entry.ts;
    const onlineData = page.online[entry.host] || {};
    const frameFresh = fresh(entry, src === 'ble' ? 3 : (src === 'demo' ? 3 : 6));
    let online = frameFresh;
    if (onlineData.online === false && (Date.now() - (onlineData.received || 0)) < 15000) online = false;
    if (src === 'demo') online = frameFresh;
    if (prefix === 'pc') setPcActionsEnabled(online);
    badge.textContent = online ? sourceLabel(src) : '离线';
    badge.className = 'badge ' + (online ? 'ok' : 'bad');
    hostEl.textContent = (entry.host || '-') + ' · ' + sourceLabel(src);
    lastEl.textContent = '最后 ' + age(ts);
    const stale = data.cpu >= 0xFF || !online;
    const logical = data.logical || data.cores.length;
    const physical = data.physical || data.cores.length;
    const coreText = logical > physical ? (physical + ' 核 / ' + logical + ' 线程') : (physical + ' 核');
    cpuEl.textContent = stale ? '--' : data.cpu + '%';
    cpuEl.style.color = stale ? 'var(--yellow)' : 'var(--blue)';
    hintEl.textContent = data.cpu >= 0xFF ? 'PC agent 未运行' :
      (!online ? 'PC agent 离线 · 等待新帧' : (coreText + ' · seq ' + data.seq));
    if (!stale) {
      const key = src + ':' + data.seq + ':' + (Math.round(ts / 100));
      if (key !== page.historyKey) {
        page.historyKey = key;
        page.history.push(Math.min(100, data.cpu));
        if (page.history.length > 60) page.history.shift();
      }
    }
    drawChart(prefix + 'Chart', page.history);
    drawCores(prefix + 'Cores', online ? data.cores : []);
    if (!online) {
      memEl.textContent = '--';
      memBar.style.width = '0';
      disksEl.innerHTML = '<div class="hint">离线 · 无数据</div>';
      topEl.textContent = 'Top1 -';
      return;
    }
    const used = (data.mem_used_kb || 0) / (1024 * 1024);
    const total = (data.mem_total_kb || 0) / (1024 * 1024);
    const pct = total ? Math.round(used / total * 100) : 0;
    memEl.textContent = used.toFixed(1) + ' / ' + total.toFixed(1) + ' GB · ' + pct + '%';
    memBar.style.width = Math.min(100, pct) + '%';
    disksEl.innerHTML = '';
    if (!data.disks || !data.disks.length) {
      disksEl.innerHTML = '<div class="hint">无数据</div>';
    } else {
      data.disks.slice(0, 4).forEach((d, i) => {
        const totalGb = (d.total_mb || 0) / 1024;
        const freeGb = (d.free_mb || 0) / 1024;
        const usedPct = totalGb ? Math.round((totalGb - freeGb) / totalGb * 100) : 0;
        const row = document.createElement('div');
        row.textContent = '卷 ' + (i + 1) + '  ' + freeGb.toFixed(1) + ' GB 可用 · 已用 ' + usedPct + '%';
        disksEl.appendChild(row);
      });
    }
    topEl.textContent = 'Top1 ' + (data.top1_name || '-') + ' ' + (data.top1 || 0) + '%';
  }

  function age(ts) {
    const s = Math.max(0, (Date.now() - ts) / 1000);
    if (s < 1) return '刚刚';
    if (s < 60) return s.toFixed(1) + 's 前';
    return (s / 60).toFixed(1) + ' 分钟前';
  }

  function canvasCtx(id) {
    const c = $(id);
    if (!c) return null;
    const dpr = Math.min(2.5, window.devicePixelRatio || 1);
    const w = c.clientWidth || 300;
    const h = c.clientHeight || 100;
    if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) {
      c.width = Math.round(w * dpr);
      c.height = Math.round(h * dpr);
    }
    const ctx = c.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    return { ctx, w, h };
  }

  function drawChart(id, values) {
    const cv = canvasCtx(id);
    if (!cv) return;
    const { ctx, w, h } = cv;
    ctx.clearRect(0, 0, w, h);
    ctx.strokeStyle = '#263241';
    ctx.lineWidth = 1;
    for (let i = 0; i < 4; i++) {
      const y = (h - 1) * i / 4;
      ctx.beginPath();
      ctx.moveTo(0, y);
      ctx.lineTo(w, y);
      ctx.stroke();
    }
    ctx.fillStyle = '#8b949e';
    ctx.font = '10px system-ui';
    ctx.fillText('60s', w - 24, 12);
    if (values.length < 2) return;
    const dx = (w - 1) / 59;
    ctx.strokeStyle = '#58a6ff';
    ctx.lineWidth = 2;
    ctx.beginPath();
    values.forEach((v, i) => {
      const x = i * dx;
      const y = (h - 1) - (Math.min(100, Math.max(0, v)) / 100) * (h - 1);
      if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    });
    ctx.stroke();
  }

  function drawCores(id, cores) {
    const cv = canvasCtx(id);
    if (!cv) return;
    const { ctx, w, h } = cv;
    ctx.clearRect(0, 0, w, h);
    const n = Math.max(1, cores.length || 1);
    const gap = 6;
    const bw = Math.max(8, (w - gap * (n - 1)) / n);
    for (let i = 0; i < n; i++) {
      const v = cores[i] || 0;
      const x = i * (bw + gap);
      ctx.strokeStyle = '#263241';
      ctx.strokeRect(x, 14, bw, h - 20);
      const fh = Math.max(0, Math.min(100, v)) / 100 * (h - 26);
      ctx.fillStyle = '#3fb950';
      ctx.fillRect(x, h - 6 - fh, bw, fh);
      ctx.fillStyle = '#8b949e';
      ctx.font = '9px system-ui';
      ctx.textAlign = 'center';
      ctx.fillText('C' + i + ' ' + v + '%', x + bw / 2, 10);
    }
    ctx.textAlign = 'left';
  }

  function markMqttOnline() {
    if (state.mqtt) return;
    state.mqtt = true;
    $('mqttDot').className = 'dot ok';
    $('mqttText').textContent = 'MQTT 在线';
    $('sub').textContent = '远程监视器 · 已连接';
  }

  function onLight(light) {
    markMqttOnline();
    renderLight(light);
  }

  function onSysmon(ev) {
    const data = b64Frame(ev.frame);
    if (!data) return;
    markMqttOnline();
    ingest(ev.role === 'pc' ? 'pc' : 'vps', 'mqtt', ev.host, data);
  }

  function onOnline(ev) {
    const page = state.pages[ev.role === 'pc' ? 'pc' : 'vps'];
    if (!page) return;
    page.online[ev.host] = Object.assign({}, ev, { received: Date.now() });
  }

  function cmdName(cmd) {
    return {
      lock: '锁屏', mute: '静音', vol_up: '音量 +', vol_down: '音量 -',
      shutdown: '关机', restart: '重启', cancel_shutdown: '取消关机',
      open: '打开程序', ping: '测试', type: '文字输入'
    }[cmd] || cmd;
  }

  function setPcActionsEnabled(online) {
    const box = $('pcActions');
    if (!box) return;
    for (const b of box.children) b.disabled = !online;
    const st = $('pcCmdStatus');
    if (!online) st.textContent = '离线不可用';
    else if (st.textContent === '离线不可用') st.textContent = '就绪';
  }

  function setBleHidEnabled(online) {
    const card = $('bleHidCard');
    if (!card) return;
    card.querySelectorAll('.touch-key, [data-hidkey], #bleText, #bleTextSend').forEach((el) => { el.disabled = !online; });
    const pill = $('bleHidStatus');
    pill.textContent = online ? 'HID 就绪' : '连接后可用';
    pill.classList.toggle('ok', online);
  }

  function renderBleDevices(devices) {
    const box = $('bleList');
    if (!box) return;
    state.ble.devices = devices || [];
    if (!state.ble.devices.length) {
      box.innerHTML = '<div class="hint">没有扫到设备。确认板子已上电、广播名是 nice!nano sysmon。</div>';
      return;
    }
    box.innerHTML = '';
    state.ble.devices.forEach((d) => {
      const btn = document.createElement('button');
      btn.className = 'ble-item';
      btn.innerHTML = '<span><div class="ble-name"></div><div class="ble-meta"></div></span>' +
        '<span class="ble-rssi"></span>';
      btn.querySelector('.ble-name').textContent = d.name || '未命名';
      btn.querySelector('.ble-meta').textContent = d.address || '';
      btn.querySelector('.ble-rssi').textContent = (d.rssi == null ? '' : d.rssi + ' dBm');
      btn.addEventListener('click', () => {
        if (!bridge || !bridge.bleConnect) { toast('演示模式：无法连接'); return; }
        $('bleScanStatus').textContent = '正在连接 ' + (d.name || d.address);
        bridge.bleConnect(d.address);
      });
      box.appendChild(btn);
    });
  }

  function updateBleState(ev) {
    const s = ev.state || 'idle';
    state.ble.state = s;
    state.ble.connected = s === 'connected';
    document.body.classList.toggle('ble-connected', s === 'connected');
    const badge = $('bleBadge');
    if (s === 'connected') {
      badge.className = 'badge ok';
      badge.textContent = '已连接';
      $('bleDevice').textContent = ev.name || 'nice!nano sysmon';
      $('bleAddr').textContent = ev.address || ('MTU ' + (ev.mtu || 23));
      $('bleScanStatus').textContent = ev.msg || '可发送近场命令';
      setBleHidEnabled(true);
      $('bleList').style.display = 'none';
    } else if (s === 'connecting') {
      badge.className = 'badge';
      badge.textContent = '连接中';
      $('bleScanStatus').textContent = ev.msg || '正在连接';
      $('bleList').style.display = 'grid';
    } else if (s === 'scanning') {
      badge.className = 'badge';
      badge.textContent = '扫描中';
      $('bleScanStatus').textContent = '正在搜索 nice!nano sysmon…';
      $('bleList').style.display = 'grid';
    } else {
      badge.className = 'badge';
      badge.textContent = s === 'error' ? '错误' : '未连接';
      if (s === 'disconnected') {
        $('bleDevice').textContent = '未连接';
        $('bleAddr').textContent = 'BLE · HID';
        $('bleScanStatus').textContent = ev.msg || '点扫描连接 nice!nano sysmon';
      }
      setBleHidEnabled(false);
      $('bleList').style.display = 'grid';
    }
    if (ev.msg && s === 'error') toast(ev.msg);
  }

  function setHidNote(text, ok) {
    const pill = $('bleHidStatus');
    if (!pill) return;
    pill.textContent = text;
    pill.classList.toggle('ok', !!ok);
  }

  function splitTypeChunks(text) {
    const chunks = [];
    let cur = '';
    let bytes = 0;
    const enc = new TextEncoder();
    Array.from(text).forEach((ch) => {
      const b = enc.encode(ch).length;
      if (cur && (bytes + b > 48 || Array.from(cur).length >= 16)) {
        chunks.push(cur);
        cur = '';
        bytes = 0;
      }
      cur += ch;
      bytes += b;
    });
    if (cur) chunks.push(cur);
    return chunks.length ? chunks : [text];
  }

  function sendBleType(text) {
    if (!bridge || !bridge.bleCommand) {
      toast('演示模式：文字未发送');
      return;
    }
    if (!state.ble.connected) {
      toast('BLE 未连接');
      return;
    }
    const chunks = splitTypeChunks(text);
    state.ble.typeTotal = chunks.length;
    state.ble.typeDone = 0;
    clearTimeout(state.ble.typeTimer);
    setHidNote(chunks.length > 1 ? '分 ' + chunks.length + ' 段发送中文…' : '已发送 · 等待 PC agent', false);
    chunks.forEach((chunk, i) => {
      setTimeout(() => {
        if (!state.ble.connected) return;
        bridge.bleCommand('type', chunk);
      }, i * 260);
    });
    state.ble.textPending = true;
    clearTimeout(state.ble.typeTimer);
    state.ble.typeTimer = setTimeout(() => {
      if (state.ble.connected && state.ble.textPending) {
        setHidNote('未收到 PC 确认', false);
      }
    }, 2200 + chunks.length * 300);
  }

  function dispatchCommand(cmd, arg, transport) {
    if (transport === 'ble') {
      if (cmd === 'type') sendBleType(arg);
      return;
    }
    sendPcCommand(cmd, arg);
  }

  function sendPcCommand(cmd, arg) {
    if (!bridge || !bridge.pcCommand) {
      toast('演示模式：命令未发送');
      return;
    }
    if ($('pcCpu').textContent === '--') {
      toast('PC agent 离线，命令未发送');
      return;
    }
    bridge.pcCommand(cmd, arg || '');
    $('pcCmdStatus').textContent = '已发送 · 等待 PC 确认';
  }

  function openCmdModal(cmd, arg, transport) {
    pcConfirm = { cmd, arg: arg || '', transport: transport || 'mqtt' };
    $('cmdTitle').textContent = '确认' + cmdName(cmd) + '？';
    $('cmdBody').textContent = cmd === 'shutdown'
      ? 'PC 将在 30 秒后关机；发送后仍可点“取消关机”。'
      : 'PC 将在 30 秒后重启；发送后仍可点“取消关机”。';
    $('cmdModal').classList.add('show');
  }

  function closeCmdModal() {
    pcConfirm = null;
    $('cmdModal').classList.remove('show');
  }

  function setupPcCommands() {
    const box = $('pcActions');
    if (!box) return;
    box.addEventListener('click', (e) => {
      const b = e.target.closest('button');
      if (!b || b.disabled) return;
      const cmd = b.dataset.cmd;
      const arg = b.dataset.arg || '';
      if (cmd === 'shutdown' || cmd === 'restart') openCmdModal(cmd, arg, 'mqtt');
      else sendPcCommand(cmd, arg);
    });
    $('cmdCancel').addEventListener('click', closeCmdModal);
    $('cmdOk').addEventListener('click', () => {
      if (!pcConfirm) return;
      const { cmd, arg, transport } = pcConfirm;
      closeCmdModal();
      dispatchCommand(cmd, arg, transport);
    });
    $('cmdModal').addEventListener('click', (e) => {
      if (e.target === $('cmdModal')) closeCmdModal();
    });
  }

  function setupBleCommands() {
    $('bleScanBtn').addEventListener('click', () => {
      if (!bridge || !bridge.bleScan) { toast('演示模式：无法扫描'); return; }
      $('bleScanStatus').textContent = '正在扫描…';
      bridge.bleScan();
    });
    $('bleDisconnectBtn').addEventListener('click', () => {
      if (bridge && bridge.bleDisconnect) bridge.bleDisconnect();
    });
    setBleHidEnabled(false);
  }

  function bleHidMouse(buttons, dx, dy, wheel) {
    if (!state.ble.connected) {
      toast('BLE 未连接，HID 未发送');
      return;
    }
    if (!bridge || !bridge.bleHidMouse) {
      toast('演示模式：HID 未发送');
      return;
    }
    bridge.bleHidMouse(buttons, dx, dy, wheel);
  }

  function haptic(ms) {
    if (navigator.vibrate) navigator.vibrate(ms || 8);
  }

  function bleHidClick(button) {
    haptic(8);
    bleHidMouse(button, 0, 0, 0);
    setTimeout(() => bleHidMouse(0, 0, 0, 0), 70);
  }

  function setupBleHid() {
    const pad = $('bleTrackpad');
    if (!pad) return;
    let track = null;
    let pendingX = 0;
    let pendingY = 0;
    let lastSend = 0;
    const pointers = new Map();
    let scrollAnchor = null;
    let wheelAcc = 0;

    function pointerAverageY() {
      let sum = 0;
      pointers.forEach((p) => { sum += p.y; });
      return pointers.size ? sum / pointers.size : 0;
    }

    pad.addEventListener('pointerdown', (e) => {
      if (!state.ble.connected) {
        toast('BLE 未连接');
        return;
      }
      e.preventDefault();
      try { pad.setPointerCapture(e.pointerId); } catch (_) {}
      pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
      if (pointers.size >= 2) {
        track = null;
        scrollAnchor = pointerAverageY();
        wheelAcc = 0;
        return;
      }
      track = {
        id: e.pointerId,
        x: e.clientX,
        y: e.clientY,
        startX: e.clientX,
        startY: e.clientY,
        start: Date.now(),
        last: Date.now(),
        moved: false
      };
      pendingX = 0;
      pendingY = 0;
    });

    pad.addEventListener('pointermove', (e) => {
      if (!pointers.has(e.pointerId)) return;
      e.preventDefault();
      pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });

      if (pointers.size >= 2) {
        const avgY = pointerAverageY();
        if (scrollAnchor === null) scrollAnchor = avgY;
        const dy = avgY - scrollAnchor;
        scrollAnchor = avgY;
        wheelAcc += dy;
        const step = 16;
        while (Math.abs(wheelAcc) >= step) {
          const dir = wheelAcc > 0 ? 1 : -1;
          bleHidMouse(0, 0, 0, dir);
          wheelAcc -= dir * step;
        }
        return;
      }

      if (!track || e.pointerId !== track.id) return;
      pendingX += e.clientX - track.x;
      pendingY += e.clientY - track.y;
      track.x = e.clientX;
      track.y = e.clientY;
      if (Math.abs(e.clientX - track.startX) + Math.abs(e.clientY - track.startY) > 3) {
        track.moved = true;
      }
      const now = Date.now();
      if (now - lastSend < 32) return;
      if (pendingX === 0 && pendingY === 0) return;
      const dx = Math.max(-60, Math.min(60, Math.round(pendingX * 1.4)));
      const dy = Math.max(-60, Math.min(60, Math.round(pendingY * 1.4)));
      pendingX = 0;
      pendingY = 0;
      lastSend = now;
      bleHidMouse(0, dx, dy, 0);
    });

    const releasePointer = (e) => {
      pointers.delete(e.pointerId);
      if (pointers.size < 2) {
        scrollAnchor = null;
        wheelAcc = 0;
      }
      if (pointers.size === 0 && track && e.pointerId === track.id) {
        const duration = Date.now() - track.start;
        if (!track.moved && duration < 320) bleHidClick(1);
        track = null;
      }
      if (pointers.size === 0) track = null;
    };
    pad.addEventListener('pointerup', releasePointer);
    pad.addEventListener('pointercancel', releasePointer);

    $('bleLeftBtn').addEventListener('click', () => bleHidClick(1));
    $('bleRightBtn').addEventListener('click', () => bleHidClick(2));
    $('bleWheelUp').addEventListener('click', () => { haptic(6); bleHidMouse(0, 0, 0, 1); });
    $('bleWheelDown').addEventListener('click', () => { haptic(6); bleHidMouse(0, 0, 0, -1); });

    document.querySelectorAll('[data-hidkey]').forEach((b) => {
      b.addEventListener('click', () => {
        if (!state.ble.connected) { toast('BLE 未连接'); return; }
        haptic(8);
        if (bridge && bridge.bleHidKey) {
          const usage = parseInt(b.dataset.hidkey, 16);
          bridge.bleHidKey(0, usage);
        }
      });
    });

    $('bleTextSend').addEventListener('click', () => {
      const text = ($('bleText').value || '');
      if (!text.trim()) return;
      if (!state.ble.connected) { toast('BLE 未连接'); return; }
      const hasWide = /[^\x00-\x7F]/.test(text);
      if (hasWide) {
        sendBleType(text);
      } else {
        if (!bridge || !bridge.bleHidText) { toast('演示模式：HID 未发送'); return; }
        bridge.bleHidText(text);
        setHidNote('ASCII 已发送', true);
        setTimeout(() => { if (state.ble.connected) setHidNote('HID 就绪', true); }, 1400);
      }
      $('bleText').value = '';
      updateTextMode();
    });

    const input = $('bleText');
    input.addEventListener('input', updateTextMode);
    input.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' && !e.isComposing) {
        e.preventDefault();
        $('bleTextSend').click();
      }
    });
    updateTextMode();
  }

  function updateTextMode() {
    const input = $('bleText');
    const label = $('bleTextMode');
    if (!input || !label) return;
    const text = input.value || '';
    label.textContent = /[^\x00-\x7F]/.test(text) ? '中文 → PC agent' : 'ASCII → HID';
  }

  window.onNative = function (ev) {    if (!ev || !ev.type) return;
    if (ev.type === 'mqtt') {
      state.mqtt = !!ev.connected;
      $('mqttDot').className = 'dot ' + (ev.connected ? 'ok' : 'bad');
      $('mqttText').textContent = ev.connected ? 'MQTT 在线' : 'MQTT 断开';
      $('sub').textContent = ev.connected ? '远程监视器 · 已连接' : '远程监视器 · 正在重连';
    } else if (ev.type === 'light') {
      onLight(ev.state || {});
    } else if (ev.type === 'sysmon') {
      onSysmon(ev);
    } else if (ev.type === 'online') {
      onOnline(ev);
    } else if (ev.type === 'services') {
      const ok = (k) => ev[k] ? k + '=OK' : k + '=FAIL';
      const parts = [];
      ['mqtt', 'http', 'ota', 'disk'].forEach((k) => { if (k in ev) parts.push(ok(k)); });
      $('cloudServices').textContent = parts.length ? '服务 ' + parts.join(' · ') : '';
    } else if (ev.type === 'pccmd') {
      if (ev.transport === 'ble') setHidNote('已发送 · 等待 PC agent', false);
      else $('pcCmdStatus').textContent = '已发送 · 等待 PC 确认';
    } else if (ev.type === 'pcack') {
      const ok = !!ev.ok;
      const msg = ev.msg || (ok ? '已执行' : '执行失败');
      if (ev.transport === 'ble' && ev.cmd === 'type') {
        state.ble.typeDone = (state.ble.typeDone || 0) + 1;
        const total = state.ble.typeTotal || 1;
        clearTimeout(state.ble.typeTimer);
        if (state.ble.typeDone >= total) {
          state.ble.textPending = false;
          setHidNote((ok ? '✓ ' : '✗ ') + msg, ok);
          setTimeout(() => { if (state.ble.connected) setHidNote('HID 就绪', true); }, 1800);
        } else {
          setHidNote('已输入 ' + state.ble.typeDone + '/' + total, ok);
        }
      } else if (ev.transport === 'ble') {
        setHidNote((ok ? '✓ ' : '✗ ') + msg, ok);
      } else {
        $('pcCmdStatus').textContent = (ok ? '✓ ' : '✗ ') + msg;
      }
      toast(cmdName(ev.cmd) + (ok ? '：' : '失败：') + msg);
    } else if (ev.type === 'ble') {
      updateBleState(ev);
    } else if (ev.type === 'ble_scan') {
      renderBleDevices(ev.devices || []);
    } else if (ev.type === 'error') {
      toast(ev.error || '操作失败');
    }
  };

  window.onNativeReady = function () {
    if (bridge) bridge.connect();
    else startDemo();
  };

  function startDemo() {
    if (demoStarted) return;
    demoStarted = true;
    $('sub').textContent = '桌面预览 · 演示数据';
    $('mqttDot').className = 'dot warn';
    $('mqttText').textContent = '演示';
    let seq = 0;
    const tick = () => {
      const t = Date.now() / 1000;
      ['pc', 'vps'].forEach((role) => {
        const base = 18 + 12 * Math.sin(t / 3 + (role === 'pc' ? 0 : 1));
        const cores = [];
        for (let i = 0; i < 8; i++) cores.push(Math.max(0, Math.min(100, Math.round(base + 9 * Math.sin(t + i)))));
        const data = {
          seq: seq & 0xffff, cpu: Math.round(base), cores,
          mem_used_kb: (5.2 + 1.5 * Math.sin(t / 4)) * 1024 * 1024,
          mem_total_kb: 16 * 1024 * 1024, disks: [
            { free_mb: 120000, total_mb: 512000 },
            { free_mb: 40000, total_mb: 256000 }
          ],
          top1: 8, top1_name: role === 'pc' ? 'python.exe' : 'nginx'
        };
        ingest(role, 'demo', role === 'pc' ? 'demo-pc' : 'demo-vps', data);
      });
      seq++;
    };
    tick();
    setInterval(tick, 1000);
  }

  let layoutMode = 'portrait';

  function applyLayout(mode, rotate) {
    layoutMode = mode === 'landscape' ? 'landscape' : 'portrait';
    const landscape = layoutMode === 'landscape';
    const card = $('bleHidCard');
    if (card) card.classList.toggle('layout-landscape', landscape);
    document.body.classList.toggle('orientation-landscape', landscape);
    document.querySelectorAll('.layout-btn').forEach((b) => {
      b.classList.toggle('active', b.dataset.layout === layoutMode);
    });
    if (rotate && bridge && bridge.setNearOrientation) {
      bridge.setNearOrientation(layoutMode);
    }
  }

  function syncOrientation() {
    const landscape = window.matchMedia && window.matchMedia('(orientation: landscape)').matches;
    applyLayout(landscape ? 'landscape' : 'portrait', false);
  }

  function setupNearLayout() {
    let lastLayoutSwitch = 0;
    const switchLayout = (mode) => {
      if (Date.now() - lastLayoutSwitch < 350) return;
      lastLayoutSwitch = Date.now();
      applyLayout(mode, true);
    };
    document.querySelectorAll('.layout-btn').forEach((b) => {
      b.addEventListener('click', () => switchLayout(b.dataset.layout));
      b.addEventListener('pointerup', () => switchLayout(b.dataset.layout));
    });
    $('nearExitBtn').addEventListener('click', () => {
      applyLayout('portrait', true);
      const lights = document.querySelector('.tab[data-page="light"]');
      if (lights) lights.click();
    });
    window.addEventListener('orientationchange', () => setTimeout(syncOrientation, 120));
    if (window.matchMedia) {
      window.matchMedia('(orientation: landscape)').addEventListener('change', syncOrientation);
    }
    syncOrientation();
  }

  document.querySelectorAll('.tab').forEach((tab) => {
    tab.addEventListener('click', () => {
      const page = tab.dataset.page;
      const near = page === 'near';
      document.body.classList.toggle('near-focus', near);
      document.body.classList.toggle('near-mode', near);
      document.querySelectorAll('.tab').forEach((t) => t.classList.toggle('active', t === tab));
      document.querySelectorAll('.page').forEach((p) => p.classList.toggle('active', p.id === 'page-' + page));
      if (near) applyLayout(layoutMode, false);
      else if (layoutMode === 'landscape') applyLayout('portrait', true);
    });
  });
  const initialTab = new URLSearchParams(location.search).get('tab') ||
    (location.hash ? location.hash.slice(1) : '');
  if (initialTab) {
    const target = document.querySelector('.tab[data-page="' + initialTab + '"]');
    if (target) target.click();
  }
  $('power').addEventListener('change', () => send({ power: $('power').checked }));
  $('bright').addEventListener('input', () => {
    $('brightVal').textContent = $('bright').value + '%';
    queueCmd({ bright: Number($('bright').value) });
  });

  buildPresets();
  buildPixels();
  setupPcCommands();
  setupBleCommands();
  setupBleHid();
  setupNearLayout();
  buildWheel();
  setColor(currentRgb);
  drawChart('pcChart', []);
  drawCores('pcCores', []);
  drawChart('cloudChart', []);
  drawCores('cloudCores', []);
  setInterval(() => {
    renderMonitor('pc');
    renderMonitor('vps');
  }, 250);

  // WebView 可能在 onPageFinished 之前就注入事件；两种路径都尝试连接。
  setTimeout(() => { if (bridge) bridge.connect(); else startDemo(); }, 700);
})();

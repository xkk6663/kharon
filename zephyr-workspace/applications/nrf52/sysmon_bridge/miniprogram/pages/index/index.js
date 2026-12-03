// pages/index/index.js — 连接、拼帧、折线图（1 Hz）

const ble = require('../../utils/ble.js');
const proto = require('../../utils/proto.js');

const HISTORY = 60; // 保留 60 个点（1 分钟）

Page({
  data: {
    status: '未连接',
    found: [],
    deviceName: '',
    mtu: 0,
    cpu: 0,
    cores: [],
    memPct: 0,
    memText: '-',
    disks: [],
    top1: '-',
    frames: 0,
    dropped: 0,
    stale: false,
  },

  onLoad() {
    this.asm = new proto.Assembler();
    this.history = [];
    this.deviceId = '';
    this.chars = null;
    this.timer = setInterval(() => {
      this.asm.sweep();
      this.setData({ dropped: this.asm.dropped });
    }, 1000);
  },

  onUnload() {
    clearInterval(this.timer);
    if (this.deviceId) {
      try { wx.stopBluetoothDevicesDiscovery({ complete: () => {} }); } catch (e) {}
      ble.closeAll(this.deviceId);
    }
  },

  async scan() {
    try {
      await ble.openAdapter();
      this.setData({ status: '扫描中…', found: [] });
      await ble.startScan((res) => {
        const list = (res.devices || []).filter((d) => d.name);
        if (list.length) {
          this.setData({ found: list.slice(-8), deviceName: list[list.length - 1].name });
        }
      });
    } catch (e) {
      this.setData({ status: e.message });
    }
  },

  async pick(e) {
    const id = e.currentTarget.dataset.id;
    const name = e.currentTarget.dataset.name || '';
    await this.link(id, name);
  },

  // 主连接流程：停扫 → 连 → 查服务/特征 → MTU → SNAP 快照 → Notify
  async link(deviceId, name) {
    try {
      this.setData({ status: '连接中…' });
      wx.stopBluetoothDevicesDiscovery({ complete: () => {} });

      await ble.connect(deviceId);
      this.deviceId = deviceId;

      const chars = await ble.findChars(deviceId);
      if (!chars.tx) throw new Error('固件没有 TX 通知特征值');
      this.chars = chars;

      let mtu = await ble.getMTU(deviceId);
      if (mtu <= 23) {
        const ok = await ble.requestMTU(deviceId, 247); // Android 才有效
        if (ok) mtu = await ble.getMTU(deviceId);
      }

      this.setData({ status: '已连接', deviceName: name, mtu });

      wx.onBLEConnectionStateChange((res) => {
        if (!res.connected) {
          this.setData({ status: '已断开，3 s 后重连' });
          setTimeout(() => this.link(deviceId, name), 3000);
        }
      });

      // 先读快照，避免等 1 s 空图
      if (chars.snap) {
        ble.readSnap(deviceId, chars.serviceId, chars.snap.uuid).catch(() => {});
      }

      await ble.enableNotify(deviceId, chars.serviceId, chars.tx.uuid, (buf) => {
        this.onPacket(buf);
      });

      ble.writeCmd(deviceId, chars.serviceId, chars.cmd.uuid, 0x01, 1); // 每帧都发
    } catch (e) {
      this.setData({ status: '连接失败：' + (e.message || e.errMsg || '未知') });
    }
  },

  onPacket(buf) {
    const frame = this.asm.feed(buf);
    if (!frame) {
      this.setData({ dropped: this.asm.dropped });
      return;
    }

    const d = proto.decode(frame);
    if (!d) return;

    this.history.push(d.cpu > 100 ? 0 : d.cpu);
    if (this.history.length > HISTORY) this.history.shift();

    const memPct = d.memTotalKb ? Math.round((d.memUsedKb / d.memTotalKb) * 100) : 0;

    this.setData({
      cpu: d.cpu === 0xff ? 0 : d.cpu,
      cores: d.cores,
      memPct,
      memText: `${(d.memUsedKb / 1024).toFixed(1)} / ${(d.memTotalKb / 1024 / 1024).toFixed(1)} GB`,
      disks: d.disks.map((x, i) => ({
        name: `卷 ${i + 1}`,
        pct: x.total ? Math.round(((x.total - x.free) / x.total) * 100) : 0,
        text: `${(x.free / 1024).toFixed(1)} GB 可用`,
      })),
      top1: `${d.top1Name} ${d.top1Pct}%`,
      frames: this.asm.frames,
      dropped: this.asm.dropped,
      stale: d.cpu === 0xff,
    });

    this.draw();
  },

  draw() {
    const q = wx.createSelectorQuery().in(this);
    q.select('#chart').fields({ node: true, size: true }).exec((res) => {
      if (!res[0] || !res[0].node) return;
      const canvas = res[0].node;
      const ctx = canvas.getContext('2d');
      const w = res[0].width;
      const h = res[0].height;

      ctx.clearRect(0, 0, w, h);

      // 网格
      ctx.strokeStyle = '#e6e8ee';
      ctx.lineWidth = 1;
      for (let i = 0; i <= 4; i++) {
        const y = (h / 4) * i;
        ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
      }

      if (this.history.length < 2) return;

      const n = this.history.length;
      const dx = w / (HISTORY - 1);
      ctx.beginPath();
      this.history.forEach((v, i) => {
        const x = i * dx;
        const y = h - (v / 100) * h;
        if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      });
      ctx.strokeStyle = '#2f6bff';
      ctx.lineWidth = 2;
      ctx.stroke();
    });
  },

  setStride(e) {
    if (this.deviceId && this.chars) {
      ble.writeCmd(this.deviceId, this.chars.serviceId, this.chars.cmd.uuid, 0x01, e.detail.value);
    }
  },
});

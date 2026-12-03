// utils/proto.js — 96 B 帧解析 + 分片拼装（与固件 / PC agent 同一份协议）
// 帧格式：docs/zephyr/27 §5.1

const MAGIC = 0xa5;
const VERSION = 0x01;
const FRAME_LEN = 96;
const FRAG_HDR = 3;

function crc16(bytes) {
  let crc = 0xffff;
  for (let i = 0; i < bytes.length; i++) {
    crc ^= bytes[i] << 8;
    for (let b = 0; b < 8; b++) {
      crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
    }
  }
  return crc;
}

function check(bytes) {
  if (bytes.length !== FRAME_LEN) return false;
  if (bytes[0] !== MAGIC || bytes[1] !== VERSION) return false;
  const got = bytes[94] | (bytes[95] << 8);
  return crc16(bytes.slice(0, 94)) === got;
}

function u16(bytes, o) { return bytes[o] | (bytes[o + 1] << 8); }
function u32(bytes, o) {
  return (bytes[o] | (bytes[o + 1] << 8) | (bytes[o + 2] << 16) | (bytes[o + 3] << 24)) >>> 0;
}

function decode(bytes) {
  if (!check(bytes)) return null;

  const ncore = bytes[9] || 1;
  const cores = [];
  for (let i = 0; i < Math.min(ncore, 8); i++) cores.push(bytes[10 + i]);

  const ndisk = bytes[30];
  const disks = [];
  for (let i = 0; i < Math.min(ndisk, 4); i++) {
    disks.push({ free: u32(bytes, 31 + i * 4), total: u32(bytes, 47 + i * 4) });
  }

  let name = '';
  for (let i = 0; i < 12; i++) {
    const c = bytes[64 + i];
    if (c === 0) break;
    name += String.fromCharCode(c);
  }

  return {
    seq: u16(bytes, 2),
    uptime: u32(bytes, 4),
    cpu: bytes[8],
    cores,
    memUsedKb: u32(bytes, 18),
    memTotalKb: u32(bytes, 22),
    swapKb: u32(bytes, 26),
    disks,
    top1Pct: bytes[63],
    top1Name: name,
  };
}

// 收端拼片：按 (seq, idx) 落格，缺片超 500 ms 丢整帧
class Assembler {
  constructor(timeoutMs = 500) {
    this.timeoutMs = timeoutMs;
    this.slots = {};
    this.frames = 0;
    this.dropped = 0;
  }

  feed(buf, now = Date.now()) {
    if (buf.byteLength < FRAG_HDR) return null;
    const seq = buf[0];
    const idx = buf[1];
    const cnt = buf[2];
    if (cnt === 0 || cnt > 40 || idx >= cnt) return null;

    let slot = this.slots[seq];
    if (!slot) {
      slot = this.slots[seq] = { cnt, parts: [], t0: now };
    }
    if (now - slot.t0 > this.timeoutMs) {
      delete this.slots[seq];
      this.dropped++;
      slot = this.slots[seq] = { cnt, parts: [], t0: now };
    }
    slot.parts[idx] = buf.slice(FRAG_HDR);

    if (slot.parts.filter(Boolean).length === cnt) {
      delete this.slots[seq];
      let total = 0;
      slot.parts.forEach((p) => { total += p.byteLength; });
      const out = new Uint8Array(total);
      let off = 0;
      slot.parts.forEach((p) => { out.set(p, off); off += p.byteLength; });
      this.frames++;
      return out;
    }
    return null;
  }

  sweep(now = Date.now()) {
    Object.keys(this.slots).forEach((k) => {
      if (now - this.slots[k].t0 > this.timeoutMs) { delete this.slots[k]; this.dropped++; }
    });
  }
}

module.exports = { MAGIC, VERSION, FRAME_LEN, crc16, check, decode, Assembler };

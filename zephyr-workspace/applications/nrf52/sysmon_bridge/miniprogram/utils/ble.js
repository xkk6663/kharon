// utils/ble.js — BLE 连接状态机（含 MTU 适配与自动重连）
// 平台差异：iOS MTU 固定 185（单片即可）；Android 默认 23（6 片），可 setBLEMTU 提到 247

const SVC = '6E400001-B5A3-F393-E0A9-E50E24DCCA9E';
const TX = '6E400003-B5A3-F393-E0A9-E50E24DCCA9E'; // Notify
const CMD = '6E400002-B5A3-F393-E0A9-E50E24DCCA9E'; // Write
const SNAP = '6E400004-B5A3-F393-E0A9-E50E24DCCA9E'; // Read

function openAdapter() {
  return new Promise((resolve, reject) => {
    wx.openBluetoothAdapter({
      success: resolve,
      fail: (err) => reject(new Error('蓝牙未开启或未授权：' + (err.errMsg || err.errCode))),
    });
  });
}

function startScan(onFound) {
  wx.onBluetoothDeviceFound(onFound);
  return new Promise((resolve, reject) => {
    wx.startBluetoothDevicesDiscovery({
      services: [SVC],            // 按广播里的主服务 UUID 过滤（固件已带 128-bit UUID）
      allowDuplicatesKey: false,
      success: resolve,
      fail: reject,
    });
  });
}

function connect(deviceId) {
  return new Promise((resolve, reject) => {
    wx.createBLEConnection({
      deviceId,
      timeout: 8000,
      success: resolve,
      fail: reject,
    });
  });
}

function getMTU(deviceId) {
  return new Promise((resolve) => {
    wx.getBLEMTU({
      deviceId,
      writeType: 'write',
      success: (res) => resolve(res.mtu || 23),
      fail: () => resolve(23),
    });
  });
}

// 主动协商 MTU：只在 Android 有效，iOS 固定值会直接失败 → 当作 185
function requestMTU(deviceId, mtu) {
  return new Promise((resolve) => {
    wx.setBLEMTU({
      deviceId,
      mtu,
      success: () => resolve(mtu),
      fail: () => resolve(null),
    });
  });
}

function findChars(deviceId) {
  return new Promise((resolve, reject) => {
    wx.getBLEDeviceServices({
      deviceId,
      success: (res) => {
        const svc = res.services.find((s) => s.uuid.toUpperCase() === SVC);
        if (!svc) return reject(new Error('没找到 sysmon 服务，检查固件广播'));
        wx.getBLEDeviceCharacteristics({
          deviceId,
          serviceId: svc.uuid,
          success: (r) => {
            const pick = (u) => r.characteristics.find((c) => c.uuid.toUpperCase() === u);
            resolve({ tx: pick(TX), cmd: pick(CMD), snap: pick(SNAP), serviceId: svc.uuid });
          },
          fail: reject,
        });
      },
      fail: reject,
    });
  });
}

function enableNotify(deviceId, serviceId, charId, onValue) {
  wx.onBLECharacteristicValueChange((res) => {
    if (res.characteristicId.toUpperCase() === charId.toUpperCase()) {
      onValue(res.value);
    }
  });
  return new Promise((resolve, reject) => {
    wx.notifyBLECharacteristicValueChange({
      deviceId,
      serviceId,
      characteristicId: charId,
      state: true,
      success: resolve,
      fail: reject,
    });
  });
}

function readSnap(deviceId, serviceId, charId) {
  return new Promise((resolve, reject) => {
    wx.readBLECharacteristicValue({
      deviceId,
      serviceId,
      characteristicId: charId,
      success: resolve,
      fail: reject,
    });
  });
}

function writeCmd(deviceId, serviceId, charId, cmd, arg) {
  const buf = new ArrayBuffer(2);
  const view = new Uint8Array(buf);
  view[0] = cmd;
  view[1] = arg;
  wx.writeBLECharacteristicValue({
    deviceId, serviceId, characteristicId: charId, value: buf, writeType: 'write',
  });
}

function closeAll(deviceId) {
  return new Promise((resolve) => {
    if (!deviceId) return resolve();
    wx.closeBLEConnection({ deviceId, complete: () => resolve() });
  });
}

module.exports = {
  SVC, TX, CMD, SNAP,
  openAdapter, startScan, connect, getMTU, requestMTU, findChars,
  enableNotify, readSnap, writeCmd, closeAll,
};

package com.kharon.monitor;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanFilter;
import android.bluetooth.le.ScanRecord;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelUuid;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;

/**
 * BLE 近场控制：手机 → nice!nano sysmon → USB CDC → PC agent。
 *
 * 只负责扫描/连接/写 CMD/收 ACK；命令签名复用 PcCommandSigner，权限与
 * 白名单在 PC agent 侧，不在手机上放宽。
 */
public class BleLink {
    public interface Listener {
        void onEvent(JSONObject event);
    }

    private static final String TAG = "KharonBle";
    private static final String SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
    private static final String CMD_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
    private static final String ACK_UUID = "6e400005-b5a3-f393-e0a9-e50e24dcca9e";
    private static final String CCC_UUID = "00002902-0000-1000-8000-00805f9b34fb";
    private static final long SCAN_MS = 8000L;

    private final Context context;
    private volatile Listener listener;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Map<String, JSONObject> found = new LinkedHashMap<>();

    private BluetoothAdapter adapter;
    private BluetoothLeScanner scanner;
    private BluetoothGatt gatt;
    private BluetoothGattCharacteristic cmdChar;
    private BluetoothGattCharacteristic ackChar;
    private boolean scanning;
    private boolean ready;
    private boolean ackRequested;
    private int mtu = 23;
    private String deviceName = "";
    private String deviceAddress = "";
    private final StringBuilder ackText = new StringBuilder();
    private final Runnable stopScanRunnable = this::stopScan;

    public BleLink(Context context, Listener listener) {
        this.context = context.getApplicationContext();
        this.listener = listener;
        BluetoothManager manager =
                (BluetoothManager) this.context.getSystemService(Context.BLUETOOTH_SERVICE);
        adapter = manager == null ? null : manager.getAdapter();
    }

    public boolean isSupported() {
        return adapter != null;
    }

    public void startScan() {
        if (adapter == null || !adapter.isEnabled()) {
            emitState("error", "蓝牙未开启");
            return;
        }
        stopScan();
        found.clear();
        emitScan();
        try {
            scanner = adapter.getBluetoothLeScanner();
            if (scanner == null) {
                emitState("error", "BLE 扫描器不可用");
                return;
            }
            List<ScanFilter> filters = new ArrayList<>();
            filters.add(new ScanFilter.Builder()
                    .setServiceUuid(new ParcelUuid(UUID.fromString(SERVICE_UUID)))
                    .build());
            ScanSettings settings = new ScanSettings.Builder()
                    .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                    .build();
            scanner.startScan(filters, settings, scanCallback);
            scanning = true;
            emitState("scanning", "");
            main.postDelayed(stopScanRunnable, SCAN_MS);
        } catch (SecurityException e) {
            emitState("error", "缺少蓝牙扫描权限");
        } catch (Exception e) {
            emitState("error", "扫描失败：" + e.getMessage());
        }
    }

    public void stopScan() {
        main.removeCallbacks(stopScanRunnable);
        if (scanner == null || !scanning) {
            scanning = false;
            return;
        }
        try {
            scanner.stopScan(scanCallback);
        } catch (Exception ignored) {
        }
        scanning = false;
    }

    public void connect(String address) {
        if (adapter == null || address == null || address.isEmpty()) {
            emitState("error", "没有可连接的设备");
            return;
        }
        stopScan();
        try {
            BluetoothDevice device = adapter.getRemoteDevice(address);
            deviceAddress = address;
            deviceName = safeName(device);
            ready = false;
            ackRequested = false;
            cmdChar = null;
            ackChar = null;
            ackText.setLength(0);
            emitState("connecting", "正在连接 " + deviceName);
            gatt = device.connectGatt(context, false, gattCallback,
                    BluetoothDevice.TRANSPORT_LE);
            if (gatt == null) {
                emitState("error", "connectGatt 返回空");
            }
        } catch (SecurityException e) {
            emitState("error", "缺少蓝牙连接权限");
        } catch (Exception e) {
            emitState("error", "连接失败：" + e.getMessage());
        }
    }

    public void disconnect() {
        stopScan();
        ready = false;
        if (gatt != null) {
            try {
                gatt.disconnect();
            } catch (Exception ignored) {
            }
            try {
                gatt.close();
            } catch (Exception ignored) {
            }
            gatt = null;
        }
        cmdChar = null;
        ackChar = null;
        emitState("disconnected", "");
    }

    public void sendCommand(String cmd, String arg) {
        if (gatt == null || cmdChar == null || !ready) {
            emitError("BLE 未连接，命令未发送");
            return;
        }
        try {
            JSONObject signed = PcCommandSigner.sign(context, cmd, arg == null ? "" : arg);
            byte[] json = signed.toString().getBytes(StandardCharsets.UTF_8);
            if (json.length == 0 || json.length > 240) {
                emitError("命令长度非法：" + json.length);
                return;
            }
            // CMD 特征值是 write-without-response；Windows/部分 ROM 单包只有 20 B，
            // 统一按 20 B 分片：首包 [0x10][total_lo][total_hi][data...]，
            // 续包 [0x11][data...]。固件按 total 重组后再转 CDC。
            java.util.List<byte[]> chunks = new java.util.ArrayList<>();
            int first = Math.min(json.length, 17);
            byte[] head = new byte[3 + first];
            head[0] = 0x10;
            head[1] = (byte) (json.length & 0xff);
            head[2] = (byte) ((json.length >> 8) & 0xff);
            System.arraycopy(json, 0, head, 3, first);
            chunks.add(head);
            int off = first;
            while (off < json.length) {
                int n = Math.min(19, json.length - off);
                byte[] cont = new byte[1 + n];
                cont[0] = 0x11;
                System.arraycopy(json, off, cont, 1, n);
                chunks.add(cont);
                off += n;
            }
            // 依次写，给 BLE 栈留出 35 ms 的发送窗口；no-response 没有回调可等。
            main.post(() -> writeChunks(chunks, 0, signed.optString("id", ""), cmd));
        } catch (Exception e) {
            emitError("命令发送失败：" + e.getMessage());
        }
    }

    private void writeChunks(java.util.List<byte[]> chunks, int index, String id, String cmd) {
        if (gatt == null || cmdChar == null) {
            emitError("BLE 连接已断开");
            return;
        }
        if (index >= chunks.size()) {
            try {
                JSONObject ev = new JSONObject();
                ev.put("type", "pccmd");
                ev.put("transport", "ble");
                ev.put("cmd", cmd);
                ev.put("id", id);
                ev.put("sent", true);
                emit(ev);
            } catch (Exception ignored) {
            }
            return;
        }
        try {
            cmdChar.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
            cmdChar.setValue(chunks.get(index));
            if (!gatt.writeCharacteristic(cmdChar)) {
                emitError("BLE 分片写入失败（" + (index + 1) + "/" + chunks.size() + "）");
                return;
            }
        } catch (Exception e) {
            emitError("BLE 分片写入异常：" + e.getMessage());
            return;
        }
        main.postDelayed(() -> writeChunks(chunks, index + 1, id, cmd), 35);
    }

    public void close() {
        stopScan();
        main.removeCallbacks(stopScanRunnable);
        if (gatt != null) {
            try {
                gatt.disconnect();
            } catch (Exception ignored) {
            }
            try {
                gatt.close();
            } catch (Exception ignored) {
            }
            gatt = null;
        }
        ready = false;
        listener = null;
    }

    // ── 近场 HID：手机当虚拟键盘/鼠标 ─────────────────────────────
    // 0x20 mouse: [buttons][dx][dy][wheel]
    // 0x21 key  : [mod][usage]
    // 0x22 text : ASCII 1..19 bytes
    public void sendHidMouse(int buttons, int dx, int dy, int wheel) {
        sendHidPacket(new byte[]{
                0x20,
                (byte) (buttons & 0xff),
                (byte) clamp8(dx),
                (byte) clamp8(dy),
                (byte) clamp8(wheel)
        });
    }

    public void sendHidKey(int mod, int usage) {
        sendHidPacket(new byte[]{
                0x21,
                (byte) (mod & 0xff),
                (byte) (usage & 0xff)
        });
    }

    public void sendHidText(String text) {
        if (text == null || text.isEmpty()) {
            return;
        }
        String ascii = text.replaceAll("[^\\x20-\\x7e]", "");
        if (ascii.isEmpty()) {
            emitError("HID 文本仅支持 ASCII");
            return;
        }
        final java.util.List<byte[]> packets = new java.util.ArrayList<>();
        for (int off = 0; off < ascii.length(); off += 18) {
            int n = Math.min(18, ascii.length() - off);
            byte[] p = new byte[1 + n];
            p[0] = 0x22;
            for (int i = 0; i < n; i++) {
                p[1 + i] = (byte) ascii.charAt(off + i);
            }
            packets.add(p);
        }
        main.post(() -> sendHidPackets(packets, 0));
    }

    private void sendHidPackets(java.util.List<byte[]> packets, int index) {
        if (index >= packets.size()) {
            return;
        }
        if (!sendHidPacket(packets.get(index))) {
            return;
        }
        main.postDelayed(() -> sendHidPackets(packets, index + 1), 70);
    }

    private boolean sendHidPacket(byte[] packet) {
        if (gatt == null || cmdChar == null || !ready) {
            emitError("BLE 未连接，HID 事件未发送");
            return false;
        }
        try {
            cmdChar.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
            cmdChar.setValue(packet);
            if (!gatt.writeCharacteristic(cmdChar)) {
                emitError("BLE HID 写入忙，已丢弃一帧");
                return false;
            }
            return true;
        } catch (SecurityException e) {
            emitError("缺少蓝牙写入权限");
            return false;
        } catch (Exception e) {
            emitError("BLE HID 写入失败：" + e.getMessage());
            return false;
        }
    }

    private static byte clamp8(int v) {
        if (v > 127) return 127;
        if (v < -127) return -127;
        return (byte) v;
    }

    private final ScanCallback scanCallback = new ScanCallback() {
        @Override
        public void onScanResult(int callbackType, ScanResult result) {
            if (result == null || result.getDevice() == null) return;
            BluetoothDevice device = result.getDevice();
            String address = device.getAddress();
            ScanRecord record = result.getScanRecord();
            String name = record == null ? null : record.getDeviceName();
            if (name == null || name.isEmpty()) name = safeName(device);
            try {
                JSONObject item = new JSONObject();
                item.put("address", address);
                item.put("name", name == null || name.isEmpty() ? "未命名" : name);
                item.put("rssi", result.getRssi());
                found.put(address, item);
                emitScan();
            } catch (Exception ignored) {
            }
        }

        @Override
        public void onScanFailed(int errorCode) {
            emitState("error", "扫描失败 code=" + errorCode);
        }
    };

    private final BluetoothGattCallback gattCallback = new BluetoothGattCallback() {
        @Override
        public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
            if (newState == BluetoothGatt.STATE_CONNECTED) {
                try {
                    g.discoverServices();
                } catch (SecurityException e) {
                    emitState("error", "缺少蓝牙连接权限");
                }
            } else if (newState == BluetoothGatt.STATE_DISCONNECTED) {
                ready = false;
                ackRequested = false;
                cmdChar = null;
                ackChar = null;
                try {
                    g.close();
                } catch (Exception ignored) {
                }
                if (gatt == g) gatt = null;
                emitState("disconnected", status == 0 ? "连接已断开" : "连接断开 status=" + status);
            }
        }

        @Override
        public void onServicesDiscovered(BluetoothGatt g, int status) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                emitState("error", "服务发现失败 status=" + status);
                return;
            }
            BluetoothGattService service = g.getService(UUID.fromString(SERVICE_UUID));
            if (service == null) {
                emitState("error", "未找到 sysmon 服务");
                return;
            }
            cmdChar = service.getCharacteristic(UUID.fromString(CMD_UUID));
            ackChar = service.getCharacteristic(UUID.fromString(ACK_UUID));
            if (cmdChar == null) {
                emitState("error", "未找到 CMD 特征值");
                return;
            }
            if (!g.requestMtu(247)) {
                enableAck();
            }
            main.postDelayed(() -> {
                if (!ready) enableAck();
            }, 1500);
        }

        @Override
        public void onMtuChanged(BluetoothGatt g, int newMtu, int status) {
            if (status == BluetoothGatt.GATT_SUCCESS) mtu = newMtu;
            enableAck();
        }

        @Override
        public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor descriptor,
                                      int status) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                ready = true;
                emitState("connected", "已连接 " + deviceName);
            } else {
                emitState("error", "订阅 ACK 失败 status=" + status);
            }
        }

        @Override
        public void onCharacteristicChanged(BluetoothGatt g,
                                            BluetoothGattCharacteristic characteristic) {
            if (characteristic == null || !ACK_UUID.equalsIgnoreCase(characteristic.getUuid().toString())) {
                return;
            }
            handleAck(characteristic.getValue());
        }

        @Override
        public void onCharacteristicChanged(BluetoothGatt g,
                                            BluetoothGattCharacteristic characteristic,
                                            byte[] value) {
            if (characteristic == null || !ACK_UUID.equalsIgnoreCase(characteristic.getUuid().toString())) {
                return;
            }
            handleAck(value);
        }
    };

    private void enableAck() {
        if (gatt == null || ackRequested) return;
        ackRequested = true;
        if (ackChar == null) {
            ready = true;
            emitState("connected", "已连接 " + deviceName + "（无 ACK 特征值）");
            return;
        }
        try {
            gatt.setCharacteristicNotification(ackChar, true);
            BluetoothGattDescriptor ccc = ackChar.getDescriptor(UUID.fromString(CCC_UUID));
            if (ccc == null) {
                ready = true;
                emitState("connected", "已连接 " + deviceName + "（无 CCC）");
                return;
            }
            ccc.setValue(BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE);
            if (!gatt.writeDescriptor(ccc)) {
                ready = true;
                emitState("connected", "已连接 " + deviceName);
            }
        } catch (SecurityException e) {
            emitState("error", "缺少蓝牙权限");
        } catch (Exception e) {
            emitState("error", "订阅 ACK 失败：" + e.getMessage());
        }
    }

    private void handleAck(byte[] value) {
        if (value == null) return;
        ackText.append(new String(value, StandardCharsets.UTF_8));
        int idx;
        while ((idx = ackText.indexOf("\n")) >= 0) {
            String line = ackText.substring(0, idx).trim();
            ackText.delete(0, idx + 1);
            if (!line.startsWith("KACK ")) continue;
            try {
                JSONObject ack = new JSONObject(line.substring(5));
                ack.put("type", "pcack");
                ack.put("transport", "ble");
                emit(ack);
            } catch (Exception e) {
                Log.d(TAG, "bad ack: " + line);
            }
        }
        if (ackText.length() > 2048) ackText.setLength(0);
    }

    private String safeName(BluetoothDevice device) {
        try {
            String name = device.getName();
            return name == null || name.isEmpty() ? "未命名" : name;
        } catch (SecurityException e) {
            return "未命名";
        }
    }

    private void emitScan() {
        try {
            JSONArray arr = new JSONArray();
            for (JSONObject o : found.values()) arr.put(o);
            JSONObject ev = new JSONObject();
            ev.put("type", "ble_scan");
            ev.put("devices", arr);
            emit(ev);
        } catch (Exception ignored) {
        }
    }

    private void emitState(String state, String message) {
        try {
            JSONObject ev = new JSONObject();
            ev.put("type", "ble");
            ev.put("state", state);
            ev.put("name", deviceName);
            ev.put("address", deviceAddress);
            ev.put("mtu", mtu);
            if (message != null && !message.isEmpty()) ev.put("msg", message);
            emit(ev);
        } catch (Exception ignored) {
        }
    }

    private void emitError(String message) {
        try {
            JSONObject ev = new JSONObject();
            ev.put("type", "error");
            ev.put("error", message);
            emit(ev);
        } catch (Exception ignored) {
        }
    }

    private void emit(JSONObject ev) {
        Listener l = listener;
        if (l == null) return;
        final JSONObject copy = ev;
        main.post(() -> {
            Listener current = listener;
            if (current != null) current.onEvent(copy);
        });
    }
}

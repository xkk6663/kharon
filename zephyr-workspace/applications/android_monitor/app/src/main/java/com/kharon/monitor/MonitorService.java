package com.kharon.monitor;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Binder;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;

import org.json.JSONObject;

/**
 * 常驻监视服务：MQTT 和 BLE 近场控制都放在这里，Activity 只做 WebView 展示。
 *
 * BLE 不是监控主通道：它只负责把手机的签名 PC 命令经 nRF 的 USB CDC
 * 送到 PC agent；资源帧仍以 MQTT 为主。
 */
public class MonitorService extends Service {
    public static final String ACTION_START = "com.kharon.monitor.action.START";
    public static final String ACTION_STOP = "com.kharon.monitor.action.STOP";

    public interface Listener {
        void onEvent(JSONObject event);
    }

    public class LocalBinder extends Binder {
        public MonitorService getService() {
            return MonitorService.this;
        }
    }

    private static final String CHANNEL_ID = "kharon-monitor";
    private static final int NOTIFICATION_ID = 1001;
    private static final long NOTIFY_MIN_INTERVAL_MS = 900;

    private final IBinder binder = new LocalBinder();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private MqttLink mqtt;
    private BleLink ble;
    private volatile Listener uiListener;

    private volatile JSONObject lastMqtt;
    private volatile JSONObject lastBle;
    private volatile JSONObject lastBleScan;
    private volatile JSONObject lastLight;
    private volatile JSONObject lastFrameEvent;
    private volatile JSONObject lastServices;
    private volatile JSONObject lastOnline;
    private volatile JSONObject lastAck;
    private volatile long lastFrameAt;

    private boolean foregroundStarted;
    private long lastNotifyAt;
    private String lastNotifyText = "";

    @Override
    public void onCreate() {
        super.onCreate();
        createNotificationChannel();

        lastMqtt = event("mqtt");
        safePut(lastMqtt, "connected", false);

        startForegroundCompat();

        mqtt = new MqttLink(this, this::handleEvent);
        mqtt.start();

        ble = new BleLink(this, this::handleEvent);
        lastBle = event("ble");
        safePut(lastBle, "state", "idle");
        safePut(lastBle, "supported", ble.isSupported());
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? null : intent.getAction();
        if (ACTION_STOP.equals(action)) {
            stopSelf();
            return START_NOT_STICKY;
        }
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }

    @Override
    public void onDestroy() {
        if (mqtt != null) {
            mqtt.stop();
            mqtt = null;
        }
        if (ble != null) {
            ble.close();
            ble = null;
        }
        uiListener = null;
        if (foregroundStarted) {
            stopForeground(STOP_FOREGROUND_REMOVE);
            foregroundStarted = false;
        }
        super.onDestroy();
    }

    /** Activity 绑定后接收事件；绑定时补发最后状态，避免切回前台一片空白。 */
    public void setUiListener(Listener listener) {
        uiListener = listener;
        if (listener == null) return;

        mainHandler.post(() -> {
            if (uiListener != listener) return;
            if (lastMqtt != null) listener.onEvent(lastMqtt);
            if (lastBle != null) listener.onEvent(lastBle);
            if (lastBleScan != null) listener.onEvent(lastBleScan);
            if (lastLight != null) listener.onEvent(lastLight);
            if (lastFrameEvent != null) listener.onEvent(lastFrameEvent);
            if (lastServices != null) listener.onEvent(lastServices);
            if (lastOnline != null) listener.onEvent(lastOnline);
            if (lastAck != null) listener.onEvent(lastAck);
        });
    }

    public void reconnectMqtt() {
        if (mqtt != null) mqtt.start();
    }

    public void publishLight(JSONObject command) {
        if (mqtt != null) mqtt.publishLight(command);
    }

    public void publishPcCommand(String cmd, String arg) {
        if (mqtt != null) mqtt.publishPcCommand(cmd, arg);
    }

    public void startBleScan() {
        if (ble != null) ble.startScan();
    }

    public void connectBle(String address) {
        if (ble != null) ble.connect(address);
    }

    public void disconnectBle() {
        if (ble != null) ble.disconnect();
    }

    public void sendBleCommand(String cmd, String arg) {
        if (ble != null) ble.sendCommand(cmd, arg);
    }

    public void sendBleHidMouse(int buttons, int dx, int dy, int wheel) {
        if (ble != null) ble.sendHidMouse(buttons, dx, dy, wheel);
    }

    public void sendBleHidKey(int mod, int usage) {
        if (ble != null) ble.sendHidKey(mod, usage);
    }

    public void sendBleHidText(String text) {
        if (ble != null) ble.sendHidText(text);
    }

    private void handleEvent(JSONObject e) {
        if (e == null) return;
        String type = e.optString("type", "");

        if ("mqtt".equals(type)) {
            lastMqtt = e;
        } else if ("ble".equals(type)) {
            lastBle = e;
        } else if ("ble_scan".equals(type)) {
            lastBleScan = e;
        } else if ("sysmon".equals(type)) {
            if ("pc".equals(e.optString("role"))) {
                lastFrameEvent = e;
                lastFrameAt = SystemClock.elapsedRealtime();
            }
        } else if ("light".equals(type)) {
            lastLight = e;
        } else if ("services".equals(type)) {
            lastServices = e;
        } else if ("online".equals(type)) {
            lastOnline = e;
        } else if ("pcack".equals(type)) {
            lastAck = e;
        }

        updateNotification(false);
        notifyUi(e);
    }

    private void notifyUi(JSONObject e) {
        Listener listener = uiListener;
        if (listener == null) return;
        mainHandler.post(() -> {
            Listener current = uiListener;
            if (current == listener) current.onEvent(e);
        });
    }

    private String statusText(long now) {
        String mqttText = lastMqtt != null && lastMqtt.optBoolean("connected")
                ? "MQTT 在线" : "MQTT 断开";
        String bleText = lastBle != null && "connected".equals(lastBle.optString("state"))
                ? "BLE 已连接" : "BLE 待机";
        String frameText;
        if (lastFrameAt <= 0) {
            frameText = "尚无帧";
        } else {
            long age = Math.max(0, (now - lastFrameAt) / 1000);
            frameText = "最后帧 " + age + "s 前";
        }
        return mqttText + " · " + bleText + " · " + frameText;
    }

    private void updateNotification(boolean force) {
        long now = SystemClock.elapsedRealtime();
        String text = statusText(now);
        if (!force && text.equals(lastNotifyText)
                && now - lastNotifyAt < NOTIFY_MIN_INTERVAL_MS) {
            return;
        }
        lastNotifyText = text;
        lastNotifyAt = now;
        try {
            NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
            if (nm != null) nm.notify(NOTIFICATION_ID, buildNotification(text));
        } catch (Exception ignored) {
        }
    }

    private Notification buildNotification(String text) {
        Intent open = new Intent(this, MainActivity.class);
        open.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        int immutable = Build.VERSION.SDK_INT >= 23 ? PendingIntent.FLAG_IMMUTABLE : 0;
        PendingIntent openPending = PendingIntent.getActivity(
                this, 0, open, PendingIntent.FLAG_UPDATE_CURRENT | immutable);

        Intent stop = new Intent(this, MonitorService.class).setAction(ACTION_STOP);
        PendingIntent stopPending = PendingIntent.getService(
                this, 1, stop, PendingIntent.FLAG_UPDATE_CURRENT | immutable);

        Notification.Builder builder;
        if (Build.VERSION.SDK_INT >= 26) {
            builder = new Notification.Builder(this, CHANNEL_ID);
        } else {
            builder = new Notification.Builder(this);
        }
        builder.setSmallIcon(R.drawable.ic_stat_monitor)
                .setContentTitle("Kharon Monitor")
                .setContentText("后台监视 · " + text)
                .setSubText("MQTT · BLE")
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setCategory(Notification.CATEGORY_SERVICE)
                .setPriority(Notification.PRIORITY_LOW)
                .setContentIntent(openPending)
                .addAction(android.R.drawable.ic_menu_close_clear_cancel, "停止监视", stopPending);
        return builder.build();
    }

    private void startForegroundCompat() {
        Notification notification = buildNotification(statusText(SystemClock.elapsedRealtime()));
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(NOTIFICATION_ID, notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        } else {
            startForeground(NOTIFICATION_ID, notification);
        }
        foregroundStarted = true;
    }

    private void createNotificationChannel() {
        if (Build.VERSION.SDK_INT < 26) return;
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm == null) return;
        NotificationChannel channel = new NotificationChannel(
                CHANNEL_ID, "Kharon 后台监视", NotificationManager.IMPORTANCE_LOW);
        channel.setDescription("保持 MQTT 连接，显示最后一帧状态");
        channel.setShowBadge(false);
        nm.createNotificationChannel(channel);
    }

    private static JSONObject event(String type) {
        JSONObject o = new JSONObject();
        safePut(o, "type", type);
        return o;
    }

    private static void safePut(JSONObject o, String key, Object value) {
        try {
            o.put(key, value);
        } catch (Exception ignored) {
        }
    }
}

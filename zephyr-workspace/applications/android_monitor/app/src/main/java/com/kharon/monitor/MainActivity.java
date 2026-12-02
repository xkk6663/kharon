package com.kharon.monitor;

import android.Manifest;
import android.app.Activity;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.view.View;
import android.webkit.JavascriptInterface;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONObject;

public class MainActivity extends Activity {
    private static final int REQ_NOTIFICATIONS = 11;
    private static final int REQ_BLE = 12;

    private WebView webView;
    private MonitorService service;
    private boolean bound;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().setStatusBarColor(Color.parseColor("#0B0F14"));
        getWindow().setNavigationBarColor(Color.parseColor("#0B0F14"));
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);

        webView = new WebView(this);
        webView.setBackgroundColor(Color.parseColor("#0B0F14"));
        WebSettings settings = webView.getSettings();
        settings.setJavaScriptEnabled(true);
        settings.setDomStorageEnabled(true);
        settings.setAllowFileAccess(true);
        settings.setAllowContentAccess(true);
        settings.setLoadWithOverviewMode(true);
        settings.setUseWideViewPort(true);
        settings.setMediaPlaybackRequiresUserGesture(true);
        if (Build.VERSION.SDK_INT >= 16) {
            WebView.setWebContentsDebuggingEnabled(true);
        }
        webView.setWebViewClient(new WebViewClient() {
            @Override
            public void onPageFinished(WebView view, String url) {
                view.evaluateJavascript("window.onNativeReady&&window.onNativeReady();", null);
            }
        });
        webView.addJavascriptInterface(new Bridge(), "KharonNative");
        setContentView(webView);

        startMonitorService();
        bindMonitorService();
        requestNotificationPermission();
        requestBlePermission();
        webView.loadUrl("file:///android_asset/www/index.html");
    }

    private void startMonitorService() {
        Intent intent = new Intent(this, MonitorService.class);
        intent.setAction(MonitorService.ACTION_START);
        if (Build.VERSION.SDK_INT >= 26) {
            startForegroundService(intent);
        } else {
            startService(intent);
        }
    }

    private void bindMonitorService() {
        if (bound) return;
        bindService(new Intent(this, MonitorService.class),
                serviceConnection, Context.BIND_AUTO_CREATE);
    }

    private final ServiceConnection serviceConnection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder binder) {
            if (!(binder instanceof MonitorService.LocalBinder)) return;
            service = ((MonitorService.LocalBinder) binder).getService();
            bound = true;
            service.setUiListener(MainActivity.this::emit);
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            service = null;
            bound = false;
        }
    };

    private void emit(JSONObject event) {
        final WebView view = webView;
        if (view == null || event == null) return;
        final String js = "window.onNative&&window.onNative(" + event.toString() + ");";
        view.post(() -> view.evaluateJavascript(js, null));
    }

    private void requestNotificationPermission() {
        if (Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS},
                    REQ_NOTIFICATIONS);
        }
    }

    private void requestBlePermission() {
        if (Build.VERSION.SDK_INT >= 31) {
            if (checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN)
                    != PackageManager.PERMISSION_GRANTED
                    || checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT)
                    != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(new String[]{
                        Manifest.permission.BLUETOOTH_SCAN,
                        Manifest.permission.BLUETOOTH_CONNECT
                }, REQ_BLE);
            }
        } else if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.ACCESS_FINE_LOCATION},
                    REQ_BLE);
        }
    }

    private boolean hasBlePermission() {
        if (Build.VERSION.SDK_INT >= 31) {
            return checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN)
                    == PackageManager.PERMISSION_GRANTED
                    && checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT)
                    == PackageManager.PERMISSION_GRANTED;
        }
        return checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                == PackageManager.PERMISSION_GRANTED;
    }

    private boolean ensureBlePermission() {
        if (hasBlePermission()) return true;
        requestBlePermission();
        emitError("error", "请先允许蓝牙权限，再重新操作");
        return false;
    }

    private void emitError(String type, String message) {
        try {
            JSONObject o = new JSONObject();
            o.put("type", type);
            o.put("error", message);
            emit(o);
        } catch (Exception ignored) {
        }
    }

    @Override
    protected void onDestroy() {
        if (service != null) {
            service.setUiListener(null);
        }
        if (bound) {
            try {
                unbindService(serviceConnection);
            } catch (Exception ignored) {
            }
            bound = false;
        }
        service = null;
        if (webView != null) {
            webView.removeJavascriptInterface("KharonNative");
            webView.destroy();
            webView = null;
        }
        super.onDestroy();
    }

    public class Bridge {
        @JavascriptInterface
        public void connect() {
            runOnUiThread(() -> {
                startMonitorService();
                bindMonitorService();
                if (service != null) service.reconnectMqtt();
            });
        }

        @JavascriptInterface
        public void publishLight(String json) {
            try {
                JSONObject command = new JSONObject(json);
                MonitorService target = service;
                if (target == null) {
                    emitError("error", "后台服务尚未就绪");
                    return;
                }
                target.publishLight(command);
            } catch (Exception e) {
                emitError("error", e.toString());
            }
        }

        @JavascriptInterface
        public void pcCommand(String cmd, String arg) {
            try {
                MonitorService target = service;
                if (target == null) {
                    emitError("error", "后台服务尚未就绪");
                    return;
                }
                target.publishPcCommand(cmd, arg == null ? "" : arg);
            } catch (Exception e) {
                emitError("error", e.toString());
            }
        }

        @JavascriptInterface
        public void bleScan() {
            runOnUiThread(() -> {
                if (!ensureBlePermission()) return;
                MonitorService target = service;
                if (target == null) {
                    emitError("error", "后台服务尚未就绪");
                    return;
                }
                target.startBleScan();
            });
        }

        @JavascriptInterface
        public void bleConnect(String address) {
            runOnUiThread(() -> {
                if (!ensureBlePermission()) return;
                MonitorService target = service;
                if (target == null) {
                    emitError("error", "后台服务尚未就绪");
                    return;
                }
                target.connectBle(address == null ? "" : address);
            });
        }

        @JavascriptInterface
        public void bleDisconnect() {
            runOnUiThread(() -> {
                MonitorService target = service;
                if (target != null) target.disconnectBle();
            });
        }

        @JavascriptInterface
        public void bleCommand(String cmd, String arg) {
            try {
                MonitorService target = service;
                if (target == null) {
                    emitError("error", "后台服务尚未就绪");
                    return;
                }
                target.sendBleCommand(cmd, arg == null ? "" : arg);
            } catch (Exception e) {
                emitError("error", e.toString());
            }
        }

        @JavascriptInterface
        public void bleHidMouse(int buttons, int dx, int dy, int wheel) {
            try {
                MonitorService target = service;
                if (target != null) target.sendBleHidMouse(buttons, dx, dy, wheel);
            } catch (Exception e) {
                emitError("error", e.toString());
            }
        }

        @JavascriptInterface
        public void bleHidKey(int mod, int usage) {
            try {
                MonitorService target = service;
                if (target != null) target.sendBleHidKey(mod, usage);
            } catch (Exception e) {
                emitError("error", e.toString());
            }
        }

        @JavascriptInterface
        public void bleHidText(String text) {
            try {
                MonitorService target = service;
                if (target != null) target.sendBleHidText(text);
            } catch (Exception e) {
                emitError("error", e.toString());
            }
        }

        @JavascriptInterface
        public void setNearOrientation(String mode) {
            runOnUiThread(() -> setRequestedOrientation("landscape".equals(mode)
                    ? ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
                    : ActivityInfo.SCREEN_ORIENTATION_PORTRAIT));
        }

        @JavascriptInterface
        public String appVersion() {
            return "0.6.1";
        }
    }
}

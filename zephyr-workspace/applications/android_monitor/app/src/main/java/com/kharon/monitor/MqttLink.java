package com.kharon.monitor;

import android.content.Context;
import android.util.Base64;

import org.eclipse.paho.client.mqttv3.IMqttDeliveryToken;
import org.eclipse.paho.client.mqttv3.MqttAsyncClient;
import org.eclipse.paho.client.mqttv3.MqttCallbackExtended;
import org.eclipse.paho.client.mqttv3.MqttConnectOptions;
import org.eclipse.paho.client.mqttv3.MqttException;
import org.eclipse.paho.client.mqttv3.MqttMessage;
import org.eclipse.paho.client.mqttv3.persist.MemoryPersistence;
import org.json.JSONObject;

import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.KeyStore;
import java.security.SecureRandom;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.util.UUID;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;
import javax.net.ssl.SSLContext;
import javax.net.ssl.TrustManagerFactory;

public class MqttLink implements MqttCallbackExtended {
    public interface Listener {
        void onEvent(JSONObject event);
    }

    private final Context context;
    private final Listener listener;
    private MqttAsyncClient client;
    private boolean starting = false;
    private String device = "s3-0001";
    private String topicDown = "d/s3-0001/down";
    private String cmdKey = "";
    private String topicCmd = "sysmon/pc/desktop/cmd";
    private String topicAck = "sysmon/pc/desktop/ack";
    private final SecureRandom random = new SecureRandom();

    public MqttLink(Context context, Listener listener) {
        this.context = context.getApplicationContext();
        this.listener = listener;
    }

    public void start() {
        if (starting) return;
        if (client != null && client.isConnected()) return;
        starting = true;
        try {
            JSONObject cfg = readConfig();
            JSONObject broker = cfg.optJSONObject("broker");
            String host = broker != null ? broker.getString("host") : cfg.getString("host");
            int port = broker != null ? broker.getInt("port") : cfg.getInt("port");
            JSONObject app = cfg.getJSONObject("app");
            device = cfg.optString("device", "s3-0001");
            topicDown = "d/" + device + "/down";
            cmdKey = cfg.optString("cmd_key", "");
            String cmdHost = cfg.optString("cmd_host", cfg.optString("pc_host", "desktop"));
            topicCmd = "sysmon/pc/" + cmdHost + "/cmd";
            topicAck = "sysmon/pc/" + cmdHost + "/ack";

            String clientId = "kharon-android-" + UUID.randomUUID().toString().substring(0, 8);
            client = new MqttAsyncClient("ssl://" + host + ":" + port, clientId,
                    new MemoryPersistence());
            client.setCallback(this);

            MqttConnectOptions options = new MqttConnectOptions();
            options.setCleanSession(true);
            options.setAutomaticReconnect(true);
            options.setConnectionTimeout(10);
            options.setKeepAliveInterval(30);
            options.setUserName(app.getString("username"));
            options.setPassword(app.getString("password").toCharArray());
            String ca = broker != null ? broker.optString("ca", "") : cfg.optString("ca", "");
            if (!ca.isEmpty()) {
                options.setSocketFactory(sslSocketFactory(ca));
            }
            client.connect(options, null, new org.eclipse.paho.client.mqttv3.IMqttActionListener() {
                @Override
                public void onSuccess(org.eclipse.paho.client.mqttv3.IMqttToken asyncActionToken) {
                    starting = false;
                    emitStatus(true, "");
                }

                @Override
                public void onFailure(org.eclipse.paho.client.mqttv3.IMqttToken asyncActionToken,
                                      Throwable exception) {
                    starting = false;
                    emitStatus(false, exception == null ? "connect failed" : exception.toString());
                }
            });
        } catch (Exception e) {
            starting = false;
            emitStatus(false, e.toString());
        }
    }

    private JSONObject readConfig() throws Exception {
        try (InputStream in = context.getAssets().open("monitor_config.json")) {
            byte[] data = new byte[in.available()];
            int off = 0;
            while (off < data.length) {
                int n = in.read(data, off, data.length - off);
                if (n <= 0) break;
                off += n;
            }
            return new JSONObject(new String(data, "UTF-8"));
        }
    }

    private javax.net.SocketFactory sslSocketFactory(String asset) throws Exception {
        CertificateFactory cf = CertificateFactory.getInstance("X.509");
        Certificate cert;
        try (InputStream in = context.getAssets().open(asset)) {
            cert = cf.generateCertificate(in);
        }
        KeyStore ks = KeyStore.getInstance(KeyStore.getDefaultType());
        ks.load(null, null);
        ks.setCertificateEntry("kharon-ca", cert);
        TrustManagerFactory tmf = TrustManagerFactory.getInstance(
                TrustManagerFactory.getDefaultAlgorithm());
        tmf.init(ks);
        SSLContext sc = SSLContext.getInstance("TLS");
        sc.init(null, tmf.getTrustManagers(), null);
        return sc.getSocketFactory();
    }

    private void emitStatus(boolean connected, String error) {
        android.util.Log.d("KharonMqtt", connected ? "connected" : "error: " + error);
        try {
            JSONObject o = new JSONObject();
            o.put("type", "mqtt");
            o.put("connected", connected);
            if (error != null && !error.isEmpty()) o.put("error", error);
            listener.onEvent(o);
        } catch (Exception ignored) {
        }
    }

    private void emit(JSONObject o) {
        listener.onEvent(o);
    }

    @Override
    public void connectComplete(boolean reconnect, String serverURI) {
        starting = false;
        emitStatus(true, "");
        try {
            client.subscribe(new String[]{
                    "d/" + device + "/up",
                    "sysmon/+/+/frame",
                    "sysmon/+/+/online",
                    "sysmon/+/+/services",
                    topicAck
            }, new int[]{0, 0, 0, 0, 1});
        } catch (MqttException e) {
            emitStatus(false, e.toString());
        }
    }

    @Override
    public void connectionLost(Throwable cause) {
        emitStatus(false, cause == null ? "connection lost" : cause.toString());
    }

    @Override
    public void messageArrived(String topic, MqttMessage message) {
        try {
            String[] parts = topic.split("/");
            if (parts.length == 3 && parts[0].equals("d") && parts[2].equals("up")) {
                JSONObject state = new JSONObject(new String(message.getPayload(), "UTF-8"));
                JSONObject o = new JSONObject();
                o.put("type", "light");
                o.put("state", state);
                emit(o);
                return;
            }
            if (parts.length == 4 && parts[0].equals("sysmon")) {
                String role = parts[1];
                String host = parts[2];
                String kind = parts[3];
                byte[] payload = message.getPayload();
                JSONObject o = new JSONObject();
                o.put("role", role);
                o.put("host", host);
                if (kind.equals("frame") && payload.length == 96) {
                    o.put("type", "sysmon");
                    o.put("frame", Base64.encodeToString(payload, Base64.NO_WRAP));
                    emit(o);
                } else if (kind.equals("online")) {
                    JSONObject data = new JSONObject(new String(payload, "UTF-8"));
                    data.put("role", role);
                    data.put("host", host);
                    data.put("type", "online");
                    emit(data);
                } else if (kind.equals("services")) {
                    JSONObject data = new JSONObject(new String(payload, "UTF-8"));
                    data.put("role", role);
                    data.put("host", host);
                    data.put("type", "services");
                    emit(data);
                } else if (kind.equals("ack")) {
                    JSONObject data = new JSONObject(new String(payload, "UTF-8"));
                    data.put("role", role);
                    data.put("host", host);
                    data.put("type", "pcack");
                    emit(data);
                }
            }
        } catch (Exception ignored) {
        }
    }

    @Override
    public void deliveryComplete(IMqttDeliveryToken token) {
    }

    public void publishLight(JSONObject command) {
        if (client == null || !client.isConnected()) {
            emitStatus(false, "mqtt not connected");
            return;
        }
        try {
            MqttMessage msg = new MqttMessage(command.toString().getBytes("UTF-8"));
            msg.setQos(0);
            msg.setRetained(false);
            client.publish(topicDown, msg);
        } catch (Exception e) {
            emitStatus(false, e.toString());
        }
    }

    public void publishPcCommand(String cmd, String arg) {
        if (client == null || !client.isConnected()) {
            emitError("MQTT 未连接，命令未发送");
            return;
        }
        if (cmdKey == null || cmdKey.length() < 32) {
            emitError("缺少命令密钥，拒绝发送");
            return;
        }
        try {
            String id = UUID.randomUUID().toString();
            long ts = System.currentTimeMillis() / 1000L;
            String nonce = randomHex(8);
            String argText = arg == null ? "" : arg;
            String canonical = id + "|" + cmd + "|" + argText + "|" + ts + "|" + nonce;
            Mac mac = Mac.getInstance("HmacSHA256");
            mac.init(new SecretKeySpec(hexToBytes(cmdKey), "HmacSHA256"));
            byte[] sig = mac.doFinal(canonical.getBytes(StandardCharsets.UTF_8));

            JSONObject o = new JSONObject();
            o.put("v", 1);
            o.put("id", id);
            o.put("cmd", cmd);
            o.put("arg", argText);
            o.put("ts", ts);
            o.put("nonce", nonce);
            o.put("sig", toHex(sig));

            MqttMessage msg = new MqttMessage(o.toString().getBytes(StandardCharsets.UTF_8));
            msg.setQos(1);
            msg.setRetained(false);
            client.publish(topicCmd, msg);

            JSONObject sent = new JSONObject();
            sent.put("type", "pccmd");
            sent.put("cmd", cmd);
            sent.put("sent", true);
            emit(sent);
        } catch (Exception e) {
            emitError("命令发送失败：" + e);
        }
    }

    private void emitError(String message) {
        try {
            JSONObject o = new JSONObject();
            o.put("type", "error");
            o.put("error", message);
            emit(o);
        } catch (Exception ignored) {
        }
    }

    private String randomHex(int bytes) {
        byte[] b = new byte[bytes];
        random.nextBytes(b);
        return toHex(b);
    }

    private static byte[] hexToBytes(String hex) {
        if (hex == null || (hex.length() & 1) != 0) throw new IllegalArgumentException("bad hex key");
        byte[] out = new byte[hex.length() / 2];
        for (int i = 0; i < out.length; i++) {
            out[i] = (byte) Integer.parseInt(hex.substring(i * 2, i * 2 + 2), 16);
        }
        return out;
    }

    private static String toHex(byte[] data) {
        StringBuilder sb = new StringBuilder(data.length * 2);
        for (byte b : data) sb.append(String.format("%02x", b & 0xff));
        return sb.toString();
    }

    public void stop() {
        try {
            if (client != null && client.isConnected()) client.disconnect();
        } catch (Exception ignored) {
        }
        try {
            if (client != null) client.close();
        } catch (Exception ignored) {
        }
        client = null;
    }
}

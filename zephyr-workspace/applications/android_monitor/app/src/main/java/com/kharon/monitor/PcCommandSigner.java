package com.kharon.monitor;

import android.content.Context;

import org.json.JSONObject;

import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.UUID;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

/** 与 MqttLink / sysmon_agent.py 保持同一套 PC 命令签名格式。 */
public final class PcCommandSigner {
    private PcCommandSigner() {
    }

    public static JSONObject sign(Context context, String cmd, String arg) throws Exception {
        String cmdKey = readCmdKey(context);
        if (cmdKey == null || cmdKey.length() < 32) {
            throw new IllegalStateException("缺少命令密钥，拒绝发送");
        }
        String argText = arg == null ? "" : arg;
        String id = UUID.randomUUID().toString();
        long ts = System.currentTimeMillis() / 1000L;
        String nonce = randomHex(8);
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
        return o;
    }

    private static String readCmdKey(Context context) throws Exception {
        try (InputStream in = context.getAssets().open("monitor_config.json")) {
            StringBuilder sb = new StringBuilder();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) {
                sb.append(new String(buf, 0, n, StandardCharsets.UTF_8));
            }
            return new JSONObject(sb.toString()).optString("cmd_key", "");
        }
    }

    private static String randomHex(int bytes) {
        byte[] b = new byte[bytes];
        new SecureRandom().nextBytes(b);
        return toHex(b);
    }

    private static byte[] hexToBytes(String hex) {
        if (hex == null || (hex.length() & 1) != 0) {
            throw new IllegalArgumentException("bad hex key");
        }
        byte[] out = new byte[hex.length() / 2];
        for (int i = 0; i < out.length; i++) {
            out[i] = (byte) Integer.parseInt(hex.substring(i * 2, i * 2 + 2), 16);
        }
        return out;
    }

    private static String toHex(byte[] data) {
        StringBuilder sb = new StringBuilder(data.length * 2);
        for (byte b : data) {
            sb.append(String.format("%02x", b & 0xff));
        }
        return sb.toString();
    }
}

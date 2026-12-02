/*
 * cloud_rpc —— 公网 MQTT 运维 RPC（L2）
 *
 * 公网控制台不能直连 NAT 后的设备，所以把局域网 HTTP 的能力收敛成一份
 * **显式白名单**，走 d/s3-0001/ops 请求 / d/s3-0001/opsresp 响应：
 *   {"rid":"...","op":"wifi.scan.start"} -> {"rid":"...","ok":true,"data":{...}}
 *
 * 安全边界（P0）：
 *   · 只执行下面 switch 里列出的 op，未知 op 一律 -ENOENT；
 *   · shell / OTA 上传这类"拿到就能改固件/敲任意命令"的能力不在此实现，
 *     永远只在 LAN 侧、且要开发者口令；
 *   · 不返回任何 WiFi 密码，只返回"有没有存密码"；
 *   · 连接/忘记/断开只作用于本机 STA 配置，不触碰 MQTT 凭据。
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/data/json.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/net/socket.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>

#include "cloud_rpc.h"
#include "cloud_mqtt.h"
#include "cred.h"
#include "ops.h"
#include "ota.h"
#include "ota_cloud.h"
#include "portal_ap.h"
#include "wifi_link.h"
#include "wifi_scan.h"

LOG_MODULE_REGISTER(cloud_rpc, LOG_LEVEL_INF);

#define RPC_PSRAM __attribute__((section(".ext_ram.bss")))

static char g_data[2300] RPC_PSRAM;
static char g_stack[700] RPC_PSRAM;
static char g_tmp[160] RPC_PSRAM;

static atomic_t g_revert_busy = ATOMIC_INIT(0);
static void revert_work_fn(struct k_work *work);
K_WORK_DEFINE(g_revert_work, revert_work_fn);

static void revert_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	int rc = boot_request_upgrade(BOOT_UPGRADE_PERMANENT);
	int sw = mcuboot_swap_type();

	if (rc != 0 || sw == BOOT_SWAP_TYPE_NONE || sw == BOOT_SWAP_TYPE_FAIL) {
		LOG_ERR("ota.revert: arm failed rc=%d swap=%d", rc, sw);
		atomic_clear(&g_revert_busy);
		return;
	}
	LOG_WRN("ota.revert: armed swap=%d, rebooting", sw);
	ops_boot_mark_clean();
	k_sleep(K_MSEC(500));
	sys_reboot(SYS_REBOOT_COLD);
}

struct rpc_req {
	char *rid;
	char *op;
	char *ssid;
	char *psk;
};

static const struct json_obj_descr rpc_req_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct rpc_req, rid, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct rpc_req, op, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct rpc_req, ssid, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct rpc_req, psk, JSON_TOK_STRING),
};

static void jesc(char *dst, size_t n, const char *src)
{
	size_t o = 0;

	if (dst == NULL || n == 0) {
		return;
	}
	for (; src != NULL && *src != '\0' && o + 2 < n; src++) {
		unsigned char c = (unsigned char)*src;

		if (c == '"' || c == '\\') {
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c < 0x20) {
			dst[o++] = ' ';
		} else {
			dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
}

static int app(char *buf, size_t n, size_t *used, const char *fmt, ...)
{
	va_list ap;
	int w;

	if (*used >= n) {
		return -ENOSPC;
	}
	va_start(ap, fmt);
	w = vsnprintf(buf + *used, n - *used, fmt, ap);
	va_end(ap);
	if (w < 0) {
		return -EIO;
	}
	*used += MIN((size_t)w, n - *used);
	return 0;
}

static int data_status(void)
{
	char ssid[48], msg[96], err[96];
	size_t u = 0;
	const char *state = link_state() == LINK_CONNECTED ? "connected" :
			    link_state() == LINK_CONNECTING ? "connecting" : "idle";

	jesc(ssid, sizeof(ssid), link_link_ssid()[0] ? link_link_ssid() : link_target_ssid());
	jesc(msg, sizeof(msg), link_msg());
	jesc(err, sizeof(err), link_err());
	app(g_data, sizeof(g_data), &u,
	    "{\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"gw\":\"%s\","
	    "\"rssi\":%d,\"reconnects\":%u,\"uptime\":%u,\"ver\":%u,"
	    "\"channel\":%u,\"msg\":\"%s\",\"last_err\":\"%s\"}",
	    state, ssid, link_ip(), link_gw(), wifi_rssi(),
	    (unsigned)link_reconnects(), (unsigned)(k_uptime_get() / 1000),
	    ota_running_version(), (unsigned)ap_current_channel(), msg, err);
	return 0;
}

static int data_scan(void)
{
	size_t u = 0;

	app(g_data, sizeof(g_data), &u, "{\"scanning\":%s,\"aps\":[",
	    scan_is_active() ? "true" : "false");
	scan_lock();
	for (int i = 0; i < scan_count() && u < sizeof(g_data) - 100; i++) {
		char ssid[48];
		const struct ap_entry *e = &scan_entries()[i];

		jesc(ssid, sizeof(ssid), e->ssid);
		app(g_data, sizeof(g_data), &u,
		    "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"sec\":%u}",
		    i ? "," : "", ssid, e->rssi, e->channel, e->security);
	}
	scan_unlock();
	app(g_data, sizeof(g_data), &u, "]}");
	return 0;
}

static int data_saved(void)
{
	size_t u = 0;

	app(g_data, sizeof(g_data), &u, "{\"saved\":[");
	for (int i = 0; i < cred_count() && u < sizeof(g_data) - 90; i++) {
		char ssid[48];
		const struct cred_item *it = cred_at(i);
		bool current = link_state() == LINK_CONNECTED &&
			       strlen(link_link_ssid()) == it->ssid_len &&
			       memcmp(link_link_ssid(), it->ssid, it->ssid_len) == 0;

		jesc(ssid, sizeof(ssid), it->ssid);
		app(g_data, sizeof(g_data), &u,
		    "%s{\"ssid\":\"%s\",\"sec\":%s,\"current\":%s}",
		    i ? "," : "", ssid, it->psk_len > 0 ? "true" : "false",
		    current ? "true" : "false");
	}
	app(g_data, sizeof(g_data), &u, "]}");
	return 0;
}

static int data_apclients(void)
{
	size_t u = 0;

	app(g_data, sizeof(g_data), &u, "{\"count\":%d,\"max\":%d,\"clients\":[",
	    ap_client_count(), AP_CLIENT_MAX);
	int sep = 0;

	for (int i = 0; i < AP_CLIENT_MAX && u < sizeof(g_data) - 90; i++) {
		const struct ap_client *c = ap_client_at(i);

		if (c == NULL) {
			continue;
		}
		uint32_t now = k_uptime_get_32();
		uint32_t sec = (now > c->joined_at) ? (now - c->joined_at) / 1000U : 0;

		app(g_data, sizeof(g_data), &u,
		    "%s{\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"sec\":%u}",
		    sep ? "," : "", c->mac[0], c->mac[1], c->mac[2],
		    c->mac[3], c->mac[4], c->mac[5], (unsigned)sec);
		sep = 1;
	}
	app(g_data, sizeof(g_data), &u, "]}");
	return 0;
}

/* 公网侧不直接读 slot 头的 flash：boot_read_bank_header() 在 MQTT/TLS
 * 回调线程里会踩 ESP32 XIP + MSPI 的坑（实测设备直接重启）。
 * 这里只回不碰 flash 的运行态：本地版本、确认位、swap 类型和 OTA 快照。
 * 两槽的具体版本仍走局域网 /api/ota/slots。 */
static int data_slots(void)
{
	size_t u = 0;

	app(g_data, sizeof(g_data), &u, "{\"local_ver\":%u,\"gate_ver\":%u}",
	    ota_running_version(), ota_gate_version());
	return 0;
}

/* 只读诊断：从设备当前网络测到 VPS 的 TCP 可达性。不发送任何数据，
 * 只是用来区分“端口被封”与“整条出口不可路由”。8843/443/80/8444/8883
 * 中 8883 是已知可用的 MQTT 基线。 */
static int data_netprobe(void)
{
	static const int ports[] = {8443, 443, 80, 8444, 8883};
	size_t u = 0;

	app(g_data, sizeof(g_data), &u, "{\"host\":\"120.76.230.17\",\"ports\":[");
	for (size_t i = 0; i < ARRAY_SIZE(ports); i++) {
		struct sockaddr_in sa = {0};
		int s = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		int err = 0;

		if (s < 0) {
			err = errno;
		} else {
			sa.sin_family = AF_INET;
			sa.sin_port = htons((uint16_t)ports[i]);
			if (zsock_inet_pton(AF_INET, "120.76.230.17",
					    &sa.sin_addr) != 1) {
				err = EINVAL;
			} else if (zsock_connect(s, (struct sockaddr *)&sa,
						 sizeof(sa)) != 0) {
				err = errno;
			}
			zsock_close(s);
		}
		app(g_data, sizeof(g_data), &u, "%s{\"port\":%d,\"errno\":%d}",
		    i ? "," : "", ports[i], err);
	}
	app(g_data, sizeof(g_data), &u, "]}");
	return 0;
}

static int data_boot(void)
{
	size_t u = 0;
	char boot[160];

	ops_boot_json(boot, sizeof(boot));
	ops_stack_json(g_stack, sizeof(g_stack), 6);
	app(g_data, sizeof(g_data), &u, "{\"boot\":%s,\"stack\":%s}", boot, g_stack);
	return 0;
}

int cloud_rpc_handle(const char *payload, size_t len, char *out, size_t out_n)
{
	struct rpc_req req = {0};
	char rid[64] = "", op[48] = "";
	char ssid[48] = "";
	int used = 0;
	int rc;
	bool ok = true;
	const char *err = NULL;
	bool has_data = true;

	if (out == NULL || out_n < 64 || payload == NULL) {
		return -EINVAL;
	}
	rc = json_obj_parse((char *)payload, len, rpc_req_descr,
			    ARRAY_SIZE(rpc_req_descr), &req);
	if (rc < 0 || req.op == NULL) {
		snprintf(out, out_n, "{\"ok\":false,\"err\":\"bad request\"}");
		return -EINVAL;
	}
	if (req.rid != NULL) {
		jesc(rid, sizeof(rid), req.rid);
	}
	jesc(op, sizeof(op), req.op);
	LOG_INF("rpc %s rid=%s", op, rid);

	if (strcmp(op, "sys.status") == 0 || strcmp(op, "wifi.status") == 0) {
		data_status();
	} else if (strcmp(op, "wifi.scan.start") == 0) {
		wifi_scan_start();
		snprintf(g_data, sizeof(g_data), "{\"scanning\":%s}",
			 scan_is_active() ? "true" : "false");
	} else if (strcmp(op, "wifi.scan.list") == 0) {
		data_scan();
	} else if (strcmp(op, "wifi.saved") == 0) {
		data_saved();
	} else if (strcmp(op, "wifi.connect") == 0) {
		char psk[65] = "";
		size_t slen, plen = 0;

		if (req.ssid == NULL || req.ssid[0] == '\0') {
			ok = false;
			err = "missing ssid";
			has_data = false;
		} else {
			jesc(ssid, sizeof(ssid), req.ssid);
			slen = strlen(req.ssid);
			if (req.psk != NULL && req.psk[0] != '\0') {
				plen = MIN(strlen(req.psk), sizeof(psk) - 1);
				memcpy(psk, req.psk, plen);
			}
			if (plen == 0) {
				int idx = cred_index(req.ssid, slen);
				const struct cred_item *it = cred_at(idx);

				if (it != NULL && it->psk_len > 0) {
					plen = it->psk_len;
					memcpy(psk, it->psk, plen);
				}
			}
			link_request_connect(req.ssid, slen, psk, plen);
			snprintf(g_data, sizeof(g_data),
				 "{\"queued\":true,\"ssid\":\"%s\",\"has_psk\":%s}",
				 ssid, plen > 0 ? "true" : "false");
		}
	} else if (strcmp(op, "wifi.forget") == 0) {
		if (req.ssid == NULL || req.ssid[0] == '\0') {
			ok = false;
			err = "missing ssid";
			has_data = false;
		} else {
			jesc(ssid, sizeof(ssid), req.ssid);
			bool removed = cred_remove(req.ssid, strlen(req.ssid));

			snprintf(g_data, sizeof(g_data),
				 "{\"removed\":%s,\"ssid\":\"%s\"}",
				 removed ? "true" : "false", ssid);
		}
	} else if (strcmp(op, "wifi.disconnect") == 0) {
		int drc = portal_disconnect();

		snprintf(g_data, sizeof(g_data), "{\"rc\":%d}", drc);
	} else if (strcmp(op, "ap.clients") == 0) {
		data_apclients();
	} else if (strcmp(op, "sys.rssi_hist") == 0) {
		link_rssi_hist_json(g_data, sizeof(g_data));
	} else if (strcmp(op, "sys.wlog") == 0) {
		ops_ev_json(g_data, sizeof(g_data));
	} else if (strcmp(op, "sys.drops") == 0) {
		ops_drop_json(g_data, sizeof(g_data));
	} else if (strcmp(op, "sys.boot") == 0) {
		data_boot();
	} else if (strcmp(op, "cloud.creds") == 0) {
		/* P0 凭据迁移：受运维令牌保护，user/pass 复用 ssid/psk 字段，
		 * 只写 NVS kharon/mqtt/*，不改任何 WiFi 凭据。 */
		if (req.ssid == NULL || req.psk == NULL ||
		    req.ssid[0] == '\0' || req.psk[0] == '\0') {
			ok = false;
			err = "missing user/pass";
			has_data = false;
		} else {
			int crc = cloud_mqtt_set_credentials(req.ssid, req.psk);

			if (crc != 0) {
				ok = false;
				err = (crc == -EBUSY) ? "credential update busy"
						     : "nvs write failed";
				has_data = false;
			} else {
				snprintf(g_data, sizeof(g_data),
					 "{\"queued\":true,\"reconnect\":true}");
			}
		}
	} else if (strcmp(op, "ota.slots") == 0) {
		data_slots();
	} else if (strcmp(op, "sys.cloud") == 0) {
		/* 只读诊断：云端 OTA 线程当前停在 check/gate/dl/verify/report 哪一步。
		 * 现场排查“设备在线但 VPS 收不到 check”时，先看这里。
		 * snapshot 返回的是带 "cloud": 键的片段，这里必须补外层花括号。 */
		snprintf(g_data, sizeof(g_data), "{%s}", ota_cloud_snapshot_json());
	} else if (strcmp(op, "sys.netprobe") == 0) {
		data_netprobe();
	} else if (strcmp(op, "ota.kick") == 0) {
		/* 受 X-Dev-Token 保护的运维踢醒：绕过节流立即发起一次 check。
		 * 不在这里直接跑网络，只给信号量，实际动作仍在 ota_cloud 专属线程。 */
		ota_cloud_check_now();
		snprintf(g_data, sizeof(g_data), "{\"queued\":true}");
	} else if (strcmp(op, "ota.revert") == 0) {
		/* 写 trailer 会阻塞 flash，放到 workqueue；回调立即回包。 */
		if (!atomic_cas(&g_revert_busy, 0, 1)) {
			ok = false;
			err = "revert busy";
			has_data = false;
		} else {
			k_work_submit(&g_revert_work);
			snprintf(g_data, sizeof(g_data),
				 "{\"queued\":true,\"reboot\":true}");
		}
	} else if (strcmp(op, "shell") == 0 || strcmp(op, "ota.upload") == 0) {
		ok = false;
		err = "disabled on public channel (LAN only)";
		has_data = false;
	} else {
		ok = false;
		err = "unknown op";
		has_data = false;
	}

	used = snprintf(out, out_n,
			"{\"rid\":\"%s\",\"op\":\"%s\",\"ok\":%s,\"ts\":%u",
			rid, op, ok ? "true" : "false", (unsigned)(k_uptime_get() / 1000));
	if (ok && has_data) {
		used += snprintf(out + used, out_n - used, ",\"data\":%s", g_data);
	} else if (!ok) {
		char esc[96];

		jesc(esc, sizeof(esc), err != NULL ? err : "failed");
		used += snprintf(out + used, out_n - used, ",\"err\":\"%s\"", esc);
	}
	used += snprintf(out + used, out_n - used, "}");
	return ok ? 0 : -EINVAL;
}

/*
 * cloud_mqtt —— 公网 MQTT 物联网通道（L2）
 *
 * 链路：设备主动出站 TLS1.2 → 120.76.230.17:8883（Mosquitto）
 *   · 用户名/密码来自 VPS /etc/mosquitto/passwd，ACL 只允许：
 *       readwrite d/s3-0001/up
 *       read      d/s3-0001/down
 *   · 复用 ota_cloud 注册的根 CA（OTA_CLOUD_SEC_TAG），不再多占一份证书内存
 *
 * 协议：
 *   下行 d/s3-0001/down  JSON 命令，和网页 /api/led/set 的 key 完全一致
 *   上行 d/s3-0001/up    retained 状态快照；LWT 掉线时云端立刻看到 online=false
 *
 * 为什么不用 1883：broker 只开 8883 TLS，明文口没有监听。
 * 为什么 OTA 期间断开：TLS 会话在 57 KB 系统堆上很贵，OTA 下载已经占着
 * mbedTLS；两者并发会把 DRAM/堆打穿。OTA 结束自动重连，状态由 retained 消息补回。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>
#include <zephyr/random/random.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "cloud_mqtt.h"
#include "cloud_rpc.h"
#include "led_engine.h"
#include "ota.h"
#include "ota_cloud.h"
#include "wifi_link.h"

LOG_MODULE_REGISTER(cloud_mqtt, LOG_LEVEL_INF);

#define MQTT_HOST       "120.76.230.17"
#define MQTT_PORT       8883
/* 编译期默认值只用于开发板首次启动；量产凭据由 NVS kharon/mqtt/* 覆盖。 */
#define MQTT_USER_DEFAULT "s3-0001"
#define MQTT_PASS_DEFAULT "KharonLed-2026-9f3c"
#define MQTT_CLIENT_ID  "s3-0001"
#define TOPIC_UP        "d/s3-0001/up"
#define TOPIC_DOWN      "d/s3-0001/down"
#define TOPIC_OPS       "d/s3-0001/ops"
#define TOPIC_OPS_RESP  "d/s3-0001/opsresp"

#define MQTT_BUF_SIZE   3072
#define MQTT_PAYLOAD_MAX 512

#define MQTT_PSRAM __attribute__((section(".ext_ram.bss")))

static uint8_t rx_buffer[MQTT_BUF_SIZE] MQTT_PSRAM;
static uint8_t tx_buffer[MQTT_BUF_SIZE] MQTT_PSRAM;
static struct mqtt_client client MQTT_PSRAM;
static struct sockaddr_in broker;
static struct zsock_pollfd fds[1];
static atomic_t g_connected = ATOMIC_INIT(0);
static atomic_t g_publish_now = ATOMIC_INIT(0);
static uint32_t g_last_pub_ms;
static int g_last_rc;

static sec_tag_t m_sec_tags[] = { OTA_CLOUD_SEC_TAG };
static char g_user[33];
static char g_pass[65];
static struct mqtt_utf8 user_utf8 = { .utf8 = (uint8_t *)g_user };
static struct mqtt_utf8 pass_utf8 = { .utf8 = (uint8_t *)g_pass };
static bool g_client_live;
static atomic_t g_creds_dirty = ATOMIC_INIT(0);

/* 凭据写入不在 MQTT 回调线程里做：settings/NVS 写 flash 会阻塞，
 * 放在系统 workqueue 执行，回调先回包，成功后由 MQTT 线程重连。 */
static char g_pending_user[33];
static char g_pending_pass[65];
static atomic_t g_cred_busy = ATOMIC_INIT(0);
static void cred_work_fn(struct k_work *work);
K_WORK_DEFINE(g_cred_work, cred_work_fn);

/* 大块 JSON 缓冲放 PSRAM，给 DRAM 腾出 TLS/MQTT 需要的空间 */
static char mqtt_led_json[1280] MQTT_PSRAM;
static char mqtt_out_json[2048] MQTT_PSRAM;
static char mqtt_payload[MQTT_PAYLOAD_MAX + 1] MQTT_PSRAM;
static char mqtt_rpc_resp[2600] MQTT_PSRAM;

static void status_publish(void);
static int publish_raw(const char *topic, const char *payload, bool retain);

/* P0：MQTT 凭据不再只吃编译期常量。首次启动没有 NVS 记录时用开发板默认值，
 * 之后由 LAN 侧 /api/cloud/creds（开发者口令）写入 kharon/mqtt/user|pass。 */
static int mqtt_settings_set(const char *name, size_t len, settings_read_cb read_cb,
			     void *cb_arg)
{
	const char *next;
	char *dst = NULL;
	size_t cap = 0;

	if (settings_name_steq(name, "user", &next) && !next) {
		dst = g_user;
		cap = sizeof(g_user);
	} else if (settings_name_steq(name, "pass", &next) && !next) {
		dst = g_pass;
		cap = sizeof(g_pass);
	} else {
		return -ENOENT;
	}
	if (len >= cap) {
		return -ENOMEM;
	}
	int rc = read_cb(cb_arg, dst, len);

	if (rc < 0) {
		return rc;
	}
	dst[len] = '\0';
	return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(kharon_mqtt, "kharon/mqtt", NULL, mqtt_settings_set,
			       NULL, NULL);

static void mqtt_creds_defaults(void)
{
	if (g_user[0] == '\0') {
		snprintf(g_user, sizeof(g_user), "%s", MQTT_USER_DEFAULT);
	}
	if (g_pass[0] == '\0') {
		snprintf(g_pass, sizeof(g_pass), "%s", MQTT_PASS_DEFAULT);
	}
}

static void broker_init(void)
{
	memset(&broker, 0, sizeof(broker));
	broker.sin_family = AF_INET;
	broker.sin_port = htons(MQTT_PORT);
	(void)zsock_inet_pton(AF_INET, MQTT_HOST, &broker.sin_addr);
}

static void client_init(void)
{
	mqtt_client_init(&client);
	broker_init();

	client.broker = &broker;
	client.evt_cb = NULL; /* set below via forward decl workaround */
	client.client_id.utf8 = (uint8_t *)MQTT_CLIENT_ID;
	client.client_id.size = strlen(MQTT_CLIENT_ID);
	user_utf8.utf8 = (uint8_t *)g_user;
	user_utf8.size = strlen(g_user);
	pass_utf8.utf8 = (uint8_t *)g_pass;
	pass_utf8.size = strlen(g_pass);
	client.user_name = &user_utf8;
	client.password = &pass_utf8;
	client.protocol_version = MQTT_VERSION_3_1_1;
	client.rx_buf = rx_buffer;
	client.rx_buf_size = sizeof(rx_buffer);
	client.tx_buf = tx_buffer;
	client.tx_buf_size = sizeof(tx_buffer);
	client.keepalive = 60;

	/* LWT：TCP 掉线时 broker 代发 offline，retained 让云端页面立刻变色 */
	static struct mqtt_topic will_topic = {
		.topic = { .utf8 = (uint8_t *)TOPIC_UP, .size = sizeof(TOPIC_UP) - 1 },
		.qos = MQTT_QOS_0_AT_MOST_ONCE,
	};
	static struct mqtt_utf8 will_msg = {
		.utf8 = (uint8_t *)"{\"dev\":\"s3-0001\",\"online\":false}",
		.size = sizeof("{\"dev\":\"s3-0001\",\"online\":false}") - 1,
	};
	client.will_topic = &will_topic;
	client.will_message = &will_msg;
	client.will_retain = 1;

	client.transport.type = MQTT_TRANSPORT_SECURE;
	client.transport.tls.config.peer_verify = TLS_PEER_VERIFY_REQUIRED;
	client.transport.tls.config.cipher_list = NULL;
	client.transport.tls.config.sec_tag_list = m_sec_tags;
	client.transport.tls.config.sec_tag_count = ARRAY_SIZE(m_sec_tags);
	/* 证书 CN/SAN 是 IP，必须用同一个字符串做主机名校验，不能用域名。 */
	client.transport.tls.config.hostname = MQTT_HOST;
}

static int publish_bytes(const char *topic, const void *payload, size_t len, bool retain)
{
	if (!atomic_get(&g_connected)) {
		return -ENOTCONN;
	}

	struct mqtt_topic mt = {
		.topic = { .utf8 = (uint8_t *)topic, .size = strlen(topic) },
		.qos = MQTT_QOS_0_AT_MOST_ONCE,
	};
	struct mqtt_publish_param param = {
		.message = {
			.topic = mt,
			.payload = { .data = (uint8_t *)payload, .len = len },
		},
		.message_id = sys_rand16_get(),
		.dup_flag = 0,
		.retain_flag = retain ? 1 : 0,
	};

	int rc = mqtt_publish(&client, &param);

	if (rc != 0) {
		LOG_WRN("mqtt publish %s failed (%d)", topic, rc);
	}
	return rc;
}

static int publish_raw(const char *topic, const char *payload, bool retain)
{
	return publish_bytes(topic, payload, strlen(payload), retain);
}

static void status_publish(void)
{
	char *led = mqtt_led_json;
	char *out = mqtt_out_json;

	led_engine_state_json(led, sizeof(mqtt_led_json));
	/* led JSON 以 '}' 结尾，直接嵌进 led 字段即可。 */
	snprintf(out, sizeof(mqtt_out_json),
		 "{\"dev\":\"s3-0001\",\"online\":true,\"ts\":%u,\"ver\":%u,"
		 "\"rssi\":%d,\"mode\":\"mqtt\",\"led\":%s}",
		 (unsigned)(k_uptime_get() / 1000), ota_running_version(),
		 (int)wifi_rssi(), led);
	(void)publish_raw(TOPIC_UP, out, true);
	g_last_pub_ms = k_uptime_get_32();
	atomic_set(&g_publish_now, 0);
}

static int subscribe_one(const char *topic, uint16_t mid)
{
	struct mqtt_topic one = {
		.topic = { .utf8 = (uint8_t *)topic, .size = strlen(topic) },
		.qos = MQTT_QOS_0_AT_MOST_ONCE,
	};
	const struct mqtt_subscription_list sub = {
		.list = &one,
		.list_count = 1,
		.message_id = mid,
	};

	int rc = mqtt_subscribe(&client, &sub);

	if (rc != 0) {
		LOG_ERR("mqtt subscribe %s failed (%d)", topic, rc);
	} else {
		LOG_INF("mqtt subscribe queued: %s (id=%u)", topic, mid);
	}
	return rc;
}

static void subscribe_down(void)
{
	/* 一条 SUBSCRIBE 里塞两个 topic 时，实测只收到第一条的 SUBACK；
	 * 这里分成两次订阅，确保 ops 通道真的挂上。 */
	(void)subscribe_one(TOPIC_DOWN, 1);
	(void)subscribe_one(TOPIC_OPS, 2);
}

static void on_publish(const struct mqtt_publish_param *p)
{
	char *payload = mqtt_payload;
	size_t want = MIN((size_t)p->message.payload.len, sizeof(mqtt_payload) - 1);
	int n = mqtt_read_publish_payload(&client, payload, want);

	if (n < 0) {
		LOG_WRN("mqtt read payload failed (%d)", n);
		return;
	}
	payload[n] = '\0';

	/* 超过缓冲的尾包丢掉，避免污染下一条命令 */
	if ((size_t)p->message.payload.len > want) {
		uint8_t sink[32];

		for (size_t left = (size_t)p->message.payload.len - want; left > 0;) {
			size_t chunk = MIN(left, sizeof(sink));

			if (mqtt_read_publish_payload(&client, sink, chunk) < 0) {
				break;
			}
			left -= chunk;
		}
	}

	LOG_INF("mqtt down: %s", payload);

	if (p->message.topic.qos == MQTT_QOS_1_AT_LEAST_ONCE) {
		struct mqtt_puback_param ack = { .message_id = p->message_id };

		(void)mqtt_publish_qos1_ack(&client, &ack);
	}

	/* ops 是运维 RPC，走独立白名单；down 仍保持原来的灯控语义。
	 * 两者用 topic 区分，避免把 {"rid":..,"op":..} 当灯命令解析。 */
	size_t tlen = p->message.topic.topic.size;
	bool is_ops = tlen == strlen(TOPIC_OPS) &&
		      memcmp(p->message.topic.topic.utf8, TOPIC_OPS, tlen) == 0;

	if (is_ops) {
		int rrc = cloud_rpc_handle(payload, (size_t)n, mqtt_rpc_resp,
					   sizeof(mqtt_rpc_resp));

		(void)publish_raw(TOPIC_OPS_RESP, mqtt_rpc_resp, false);
		LOG_INF("rpc resp rc=%d", rrc);
		atomic_set(&g_publish_now, 1);
		return;
	}

	int rc = led_engine_apply_json(payload);

	if (rc != 0) {
		LOG_WRN("mqtt command not understood: %s", payload);
	}
	/* 连续调色/拖滑条会以 20~50 Hz 下发；每条都回一份 1.8 KB 状态会把
	 * TLS 和 Broker 打满，也会让设备看起来"慢半拍"。这里只置脏标记，
	 * 由主循环按 300 ms 上限合并回传。 */
	atomic_set(&g_publish_now, 1);
}

static void mqtt_evt_handler(struct mqtt_client *c, const struct mqtt_evt *evt)
{
	ARG_UNUSED(c);

	switch (evt->type) {
	case MQTT_EVT_CONNACK:
		if (evt->result != 0) {
			LOG_ERR("mqtt CONNACK error %d", evt->result);
			break;
		}
		atomic_set(&g_connected, 1);
		g_last_rc = 0;
		LOG_INF("mqtt connected to %s:%d as %s", MQTT_HOST, MQTT_PORT, g_user);
		subscribe_down();
		status_publish();
		break;

	case MQTT_EVT_DISCONNECT:
		LOG_INF("mqtt disconnected (%d)", evt->result);
		atomic_set(&g_connected, 0);
		break;

	case MQTT_EVT_SUBACK:
		LOG_INF("mqtt SUBACK id=%u", evt->param.suback.message_id);
		break;

	case MQTT_EVT_PUBLISH:
		on_publish(&evt->param.publish);
		break;

	case MQTT_EVT_PINGRESP:
		break;

	default:
		break;
	}
}

/* mqtt_client_init 之后立即挂 callback（初始化顺序上不能引用前面的 static） */
static void client_start(void)
{
	client_init();
	client.evt_cb = mqtt_evt_handler;
	g_client_live = true;
}

static int wait_fd(int timeout_ms)
{
	fds[0].fd = client.transport.tls.sock;
	fds[0].events = ZSOCK_POLLIN;
	return zsock_poll(fds, 1, timeout_ms);
}

static int mqtt_try_connect(void)
{
	client_start();

	int rc = mqtt_connect(&client);

	if (rc != 0) {
		g_last_rc = rc;
		LOG_WRN("mqtt_connect failed (%d)", rc);
		mqtt_abort(&client);
		g_client_live = false;
		return rc;
	}

	/* 等 CONNACK：最多 5 s，期间只喂 input */
	for (int i = 0; i < 50 && !atomic_get(&g_connected); i++) {
		if (wait_fd(100) > 0) {
			rc = mqtt_input(&client);
			if (rc != 0) {
				g_last_rc = rc;
				LOG_WRN("mqtt_input after connect failed (%d)", rc);
				break;
			}
		}
	}

	if (!atomic_get(&g_connected)) {
		mqtt_abort(&client);
		g_client_live = false;
		return -ETIMEDOUT;
	}
	return 0;
}

static void mqtt_disconnect_quiet(void)
{
	if (!g_client_live) {
		atomic_set(&g_connected, 0);
		return;
	}
	if (atomic_get(&g_connected)) {
		(void)mqtt_disconnect(&client, NULL);
	}
	mqtt_abort(&client);
	atomic_set(&g_connected, 0);
	g_client_live = false;
}

static void mqtt_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_msleep(3000);

	while (true) {
		/* OTA 正在下载/校验：TLS 让位，避免两套 mbedTLS 并发吃穿系统堆 */
		if (ota_is_active()) {
			if (atomic_get(&g_connected)) {
				LOG_INF("mqtt paused for OTA");
				mqtt_disconnect_quiet();
			}
			k_msleep(5000);
			continue;
		}

		/* 凭据写入 NVS 后由线程自己断开重连，避免在 HTTP 回调里碰 TLS 状态机 */
	if (atomic_get(&g_creds_dirty)) {
		atomic_clear(&g_creds_dirty);
		mqtt_disconnect_quiet();
		LOG_INF("mqtt credentials reloaded");
		continue;
	}

	if (link_state() != LINK_CONNECTED || link_ip() == NULL) {
			if (atomic_get(&g_connected)) {
				mqtt_disconnect_quiet();
			}
			k_msleep(3000);
			continue;
		}

		if (!atomic_get(&g_connected)) {
			if (mqtt_try_connect() != 0) {
				k_msleep(15000);
			}
			continue;
		}

		int prc = wait_fd(20);

		if (prc > 0) {
			int rc = mqtt_input(&client);

			if (rc != 0) {
				LOG_WRN("mqtt_input failed (%d)", rc);
				mqtt_disconnect_quiet();
				k_msleep(5000);
				continue;
			}
		} else if (prc < 0) {
			LOG_WRN("mqtt poll failed (%d)", errno);
			mqtt_disconnect_quiet();
			k_msleep(5000);
			continue;
		}

		int lrc = mqtt_live(&client);

		if (lrc != 0 && lrc != -EAGAIN) {
			LOG_WRN("mqtt_live failed (%d)", lrc);
			mqtt_disconnect_quiet();
			k_msleep(5000);
			continue;
		}

		uint32_t since = k_uptime_get_32() - g_last_pub_ms;

		if ((since >= 300u && atomic_get(&g_publish_now)) || since > 15000u) {
			status_publish();
		}
	}
}

/* mbedTLS 客户端握手在 4 KB 栈上会溢出；RPC 在 PUBLISH 回调里还要跑
 * json_obj_parse + snprintf，8 KB 实测会在 sys.status 回包后挂死。
 * 抬到 16 KB，并放进 PSRAM，避免挤占 DRAM。 */
#define MQTT_STACK_SIZE 16384
static uint8_t __aligned(ARCH_STACK_PTR_ALIGN) mqtt_stack[MQTT_STACK_SIZE]
	__attribute__((section(".ext_ram.bss")));
static struct k_thread mqtt_thread_obj;
static bool mqtt_thread_started;

void cloud_mqtt_start(void)
{
	if (mqtt_thread_started) {
		return;
	}
	mqtt_creds_defaults();
	mqtt_thread_started = true;
	k_thread_create(&mqtt_thread_obj, (k_thread_stack_t *)mqtt_stack,
			MQTT_STACK_SIZE, mqtt_thread, NULL, NULL, NULL,
			5, 0, K_NO_WAIT);
	k_thread_name_set(&mqtt_thread_obj, "cloud_mqtt");
	LOG_INF("cloud mqtt worker ready (%s:%d, stack=%d in PSRAM)",
		MQTT_HOST, MQTT_PORT, MQTT_STACK_SIZE);
}
bool cloud_mqtt_connected(void)
{
	return atomic_get(&g_connected) != 0;
}

void cloud_mqtt_status_json(char *out, size_t len)
{
	snprintf(out, len,
		 "{\"connected\":%s,\"host\":\"%s\",\"port\":%d,\"user\":\"%s\","
		 "\"up\":\"%s\",\"down\":\"%s\",\"ops\":\"%s\",\"opsresp\":\"%s\",\"rc\":%d}",
		 cloud_mqtt_connected() ? "true" : "false", MQTT_HOST, MQTT_PORT,
		 g_user, TOPIC_UP, TOPIC_DOWN, TOPIC_OPS, TOPIC_OPS_RESP, g_last_rc);
}

static void cred_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	int rc = settings_save_one("kharon/mqtt/user", g_pending_user,
				   strlen(g_pending_user));

	if (rc == 0) {
		rc = settings_save_one("kharon/mqtt/pass", g_pending_pass,
				       strlen(g_pending_pass));
	}
	if (rc != 0) {
		LOG_ERR("mqtt credential persist failed rc=%d", rc);
		atomic_clear(&g_cred_busy);
		return;
	}
	snprintf(g_user, sizeof(g_user), "%s", g_pending_user);
	snprintf(g_pass, sizeof(g_pass), "%s", g_pending_pass);
	atomic_set(&g_creds_dirty, 1);
	LOG_INF("mqtt credentials persisted, reconnect queued");
	atomic_clear(&g_cred_busy);
}

int cloud_mqtt_set_credentials(const char *user, const char *pass)
{
	if (user == NULL || pass == NULL || user[0] == '\0' || pass[0] == '\0' ||
	    strlen(user) >= sizeof(g_pending_user) ||
	    strlen(pass) >= sizeof(g_pending_pass)) {
		return -EINVAL;
	}
	if (!atomic_cas(&g_cred_busy, 0, 1)) {
		return -EBUSY;
	}
	snprintf(g_pending_user, sizeof(g_pending_user), "%s", user);
	snprintf(g_pending_pass, sizeof(g_pending_pass), "%s", pass);
	k_work_submit(&g_cred_work);
	return 0;
}

void cloud_mqtt_publish_state(void)
{
	atomic_set(&g_publish_now, 1);
}

/*
 * sysmon_bridge — nice!nano (nRF52840) 侧桥接固件
 *
 * 职责（严格只做这三件事，见 docs/zephyr/27 号文 §4.1）：
 *   1. 从 USB CDC ACM 收 96 B 定长帧（0xA5 magic + CRC16 校验）
 *   2. 按 ATT_MTU 分片，用 BLE Notify 发出去
 *   3. 提供 SNAP 读（重连后一次读齐最新帧）与 CMD 写（调速/开关详情）
 *
 * 不做：不采样、不计算、不存历史。板子是「笨管道」。
 *
 * 串口方向约定：RX = 帧（来自 PC agent）；TX = 日志（printk 走同一个 CDC）。
 * 两者方向相反，不会互相干扰；PC 侧解析器按 magic+CRC 只捡帧，其余当日志显示。
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbd_msg.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>
#include <hal/nrf_power.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "sysmon_proto.h"

#define SYSMON_DEV_NAME "nice!nano sysmon"

/* ── UUID：NUS 家族（6e400001-…），第 3/4 个特征值是本方案扩展 ───────── */
#define SYSMON_SVC_UUID  BT_UUID_128_ENCODE(0x6e400001, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
#define SYSMON_TX_UUID   BT_UUID_128_ENCODE(0x6e400003, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
#define SYSMON_CMD_UUID  BT_UUID_128_ENCODE(0x6e400002, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
#define SYSMON_SNAP_UUID BT_UUID_128_ENCODE(0x6e400004, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
/* 近场控制 ACK：nRF 收到 PC agent 的 KACK 行后，从这里 Notify 给手机。
 * 不塞进 6e400003，避免和 96 B 帧分片抢同一条通知流。 */
#define SYSMON_ACK_UUID  BT_UUID_128_ENCODE(0x6e400005, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)

/* 广播里用的 128-bit UUID 字节序：等价于
 * BT_UUID_128_ENCODE(0x6e400001, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e) 的展开值
 * （字段逆序 + 每段小端；共 16 B，少写一个字节就会让广播 UUID 与服务 UUID 对不上） */
static const uint8_t svc_uuid128_le[16] = {
	0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
	0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e,
};

/* ── 统计（只能靠 BLE 或日志看，没有调试器） ───────────────────────── */
static atomic_t cnt_frames_rx;
static atomic_t cnt_crc_err;
static atomic_t cnt_no_sub;
static atomic_t cnt_notify_err;
static atomic_t cnt_notify_ok;

/* ── 最新帧（SNAP 读、Notify 都从这份拷贝取） ─────────────────────── */
static K_MUTEX_DEFINE(latest_lock);
static uint8_t latest_frame[SYSMON_FRAME_LEN];
static uint8_t latest_seq8;

static struct k_sem frame_sem;
static struct bt_conn *active_conn;
static bool notify_on;
static bool ack_notify_on;

/* ── 近场控制：BLE CMD 0x03 + JSON → CDC → PC agent ─────────────────
 * PC agent 回 `KACK <json>\n`，rx_thread 识别后从 ACK 特征值 Notify 给手机。
 * 只做搬运，不解析签名；权限/时间窗/白名单全部在 PC agent 侧。
 */
struct pc_cmd_msg {
	uint16_t len;
	char json[250];
};

K_MSGQ_DEFINE(pc_cmd_q, sizeof(struct pc_cmd_msg), 4, 4);

/* ── USB HID：手机近场当虚拟键盘/鼠标 ───────────────────────────────
 * 复用 kharon_probe 里已经验证过的 boot keyboard + mouse HID。
 * BLE 侧只收二进制 HID 事件，USB 侧由 HID class 提交 report；
 * 这条路径不经过 PC agent，也不做 HMAC（近距离专用）。
 */
static const struct device *kbd_dev;
static const struct device *mouse_dev;
static volatile bool kbd_ready;
static volatile bool mouse_ready;

static uint8_t kbd_report[8] __aligned(4);
static uint8_t mouse_report[4] __aligned(4);

static const uint8_t kbd_desc[] = HID_KEYBOARD_REPORT_DESC();
static const uint8_t mouse_desc[] = HID_MOUSE_REPORT_DESC(2);

static void kbd_iface_ready(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);
	kbd_ready = ready;
}

static void mouse_iface_ready(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);
	mouse_ready = ready;
}

static int hid_get_report(const struct device *dev, const uint8_t type,
			  const uint8_t id, const uint16_t len, uint8_t *const buf)
{
	const uint8_t *report;
	uint16_t size;

	ARG_UNUSED(id);

	if (dev == kbd_dev) {
		report = kbd_report;
		size = sizeof(kbd_report);
	} else if (dev == mouse_dev) {
		report = mouse_report;
		size = sizeof(mouse_report);
	} else {
		return -ENODEV;
	}

	if (type != HID_REPORT_TYPE_INPUT) {
		return -ENOTSUP;
	}
	if (len < size) {
		return -ENOMEM;
	}

	memcpy(buf, report, size);
	return size;
}

static int hid_set_report(const struct device *dev, const uint8_t type,
			  const uint8_t id, const uint16_t len,
			  const uint8_t *const buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(type);
	ARG_UNUSED(id);
	ARG_UNUSED(len);
	ARG_UNUSED(buf);
	return 0;
}

static void hid_set_protocol(const struct device *dev, const uint8_t proto)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(proto);
}

static const struct hid_device_ops kbd_ops = {
	.iface_ready = kbd_iface_ready,
	.get_report = hid_get_report,
	.set_report = hid_set_report,
	.set_protocol = hid_set_protocol,
};

static const struct hid_device_ops mouse_ops = {
	.iface_ready = mouse_iface_ready,
	.get_report = hid_get_report,
	.set_report = hid_set_report,
	.set_protocol = hid_set_protocol,
};

static int kbd_send(const uint8_t report[8])
{
	if (!kbd_ready || kbd_dev == NULL) {
		return -EAGAIN;
	}
	return hid_device_submit_report(kbd_dev, 8, report);
}

static int mouse_send(const uint8_t report[4])
{
	if (!mouse_ready || mouse_dev == NULL) {
		return -EAGAIN;
	}
	return hid_device_submit_report(mouse_dev, 4, report);
}

static void kbd_tap(uint8_t usage, uint8_t mod)
{
	uint8_t press[8] = {0};
	uint8_t release[8] = {0};

	press[0] = mod;
	press[2] = usage;
	(void)kbd_send(press);
	k_sleep(K_MSEC(250));
	(void)kbd_send(release);
	k_sleep(K_MSEC(20));
}

static bool ascii_to_hid(char c, uint8_t *mod, uint8_t *usage)
{
	*mod = 0;

	if (c >= 'a' && c <= 'z') {
		*usage = (uint8_t)(0x04 + (c - 'a'));
		return true;
	}
	if (c >= 'A' && c <= 'Z') {
		*usage = (uint8_t)(0x04 + (c - 'A'));
		*mod = 0x02; /* left shift */
		return true;
	}
	if (c >= '1' && c <= '9') {
		*usage = (uint8_t)(0x1E + (c - '1'));
		return true;
	}
	if (c == '0') {
		*usage = 0x27;
		return true;
	}

	switch (c) {
	case ' ':  *usage = 0x2C; return true;
	case '\n':
	case '\r': *usage = 0x28; return true;
	case '\t': *usage = 0x2B; return true;
	case '\b': *usage = 0x2A; return true;
	case '-':  *usage = 0x2D; return true;
	case '_':  *usage = 0x2D; *mod = 0x02; return true;
	case '=':  *usage = 0x2E; return true;
	case '+':  *usage = 0x2E; *mod = 0x02; return true;
	case '[':  *usage = 0x2F; return true;
	case '{':  *usage = 0x2F; *mod = 0x02; return true;
	case ']':  *usage = 0x30; return true;
	case '}':  *usage = 0x30; *mod = 0x02; return true;
	case '\\': *usage = 0x31; return true;
	case '|':  *usage = 0x31; *mod = 0x02; return true;
	case ';':  *usage = 0x33; return true;
	case ':':  *usage = 0x33; *mod = 0x02; return true;
	case '\'': *usage = 0x34; return true;
	case '"':  *usage = 0x34; *mod = 0x02; return true;
	case '`':  *usage = 0x35; return true;
	case '~':  *usage = 0x35; *mod = 0x02; return true;
	case ',':  *usage = 0x36; return true;
	case '<':  *usage = 0x36; *mod = 0x02; return true;
	case '.':  *usage = 0x37; return true;
	case '>':  *usage = 0x37; *mod = 0x02; return true;
	case '/':  *usage = 0x38; return true;
	case '?':  *usage = 0x38; *mod = 0x02; return true;
	case '!':  *usage = 0x1E; *mod = 0x02; return true;
	case '@':  *usage = 0x1F; *mod = 0x02; return true;
	case '#':  *usage = 0x20; *mod = 0x02; return true;
	case '$':  *usage = 0x21; *mod = 0x02; return true;
	case '%':  *usage = 0x22; *mod = 0x02; return true;
	case '^':  *usage = 0x23; *mod = 0x02; return true;
	case '&':  *usage = 0x24; *mod = 0x02; return true;
	case '*':  *usage = 0x25; *mod = 0x02; return true;
	case '(':  *usage = 0x26; *mod = 0x02; return true;
	case ')':  *usage = 0x27; *mod = 0x02; return true;
	default:
		return false;
	}
}

struct hid_msg {
	uint8_t type; /* 1=mouse, 2=key, 3=text */
	uint8_t a;
	uint8_t b;
	int8_t dx;
	int8_t dy;
	int8_t wheel;
	uint8_t len;
	char text[19];
};

K_MSGQ_DEFINE(hid_q, sizeof(struct hid_msg), 16, 4);

static void hid_enqueue(const struct hid_msg *m)
{
	struct hid_msg copy = *m;

	/* 队列满时静默丢弃：轨迹球事件宁可丢一帧，也不能阻塞 BLE 回调。 */
	(void)k_msgq_put(&hid_q, &copy, K_NO_WAIT);
}

static void hid_mouse_event(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel)
{
	struct hid_msg m = {
		.type = 1,
		.a = buttons,
		.dx = dx,
		.dy = dy,
		.wheel = wheel,
	};

	hid_enqueue(&m);
}

static void hid_key_event(uint8_t mod, uint8_t usage)
{
	struct hid_msg m = {
		.type = 2,
		.a = mod,
		.b = usage,
	};

	hid_enqueue(&m);
}

static void hid_text_event(const char *text, uint8_t len)
{
	struct hid_msg m = {0};

	if (len > sizeof(m.text)) {
		len = sizeof(m.text);
	}
	m.type = 3;
	m.len = len;
	memcpy(m.text, text, len);
	hid_enqueue(&m);
}

static void hid_thread(void *p1, void *p2, void *p3)
{
	struct hid_msg m;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		if (k_msgq_get(&hid_q, &m, K_FOREVER) != 0) {
			continue;
		}
		if (m.type == 1) {
			memset(mouse_report, 0, sizeof(mouse_report));
			mouse_report[0] = m.a;
			mouse_report[1] = (uint8_t)m.dx;
			mouse_report[2] = (uint8_t)m.dy;
			mouse_report[3] = (uint8_t)m.wheel;
			(void)mouse_send(mouse_report);
		} else if (m.type == 2) {
			kbd_tap(m.b, m.a);
		} else if (m.type == 3) {
			for (uint8_t i = 0; i < m.len; i++) {
				uint8_t mod = 0, usage = 0;

				if (ascii_to_hid(m.text[i], &mod, &usage)) {
					kbd_tap(usage, mod);
				}
			}
		}
	}
}

K_THREAD_DEFINE(hid_tid, 2048, hid_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(7), 0, 0);

/* 0x10/0x11 分片组装：Windows/Android 的 write-without-response 单包上限
 * 往往只有 20 B，签名 JSON 必须分块。 */
static struct {
	uint16_t total;
	uint16_t got;
	char json[250];
} pc_asm;

#define PC_ACK_LINE_MAX 256

/* ── 1200 bps touch：应用态直接跳 UF2 bootloader ─────────────────────
 * Adafruit / nice!nano 系 bootloader 在软复位前看到 GPREGRET == 0x57
 * 就会停在 UF2 模式。这样 PC 侧 open(1200) + close 即可代替双击复位。
 */
#define ADAFRUIT_UF2_GPREGRET 0x57u

static void bootloader_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	nrf_power_gpregret_set(NRF_POWER, 0, ADAFRUIT_UF2_GPREGRET);
	sys_reboot(SYS_REBOOT_WARM);
}

K_WORK_DELAYABLE_DEFINE(bootloader_work, bootloader_work_handler);

/* 统一的进 bootloader 请求：只排队，不在 USB 回调/串口 ISR 里直接 reboot。 */
static void request_bootloader(void)
{
	k_work_reschedule(&bootloader_work, K_MSEC(50));
}

/* CMD 参数 */
static uint8_t notify_stride = 1;   /* 每 N 帧发一次，1..10 */
static uint8_t want_top3;

/* ── GATT ─────────────────────────────────────────────────────────── */

static void tx_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	notify_on = (value == BT_GATT_CCC_NOTIFY);
}

static void ack_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	ack_notify_on = (value == BT_GATT_CCC_NOTIFY);
}

/* 把 PC agent 的 KACK 行按 MTU 分块 Notify；手机侧按 \n 拼回一行。 */

/* SNAP：读最近一帧完整 96 B */
static ssize_t snap_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 void *buf, uint16_t len, uint16_t offset)
{
	uint8_t snap[SYSMON_FRAME_LEN];

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	k_mutex_lock(&latest_lock, K_FOREVER);
	memcpy(snap, latest_frame, sizeof(snap));
	k_mutex_unlock(&latest_lock);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, snap, sizeof(snap));
}

static void pc_cmd_enqueue(void)
{
	if (pc_asm.total == 0u || pc_asm.got != pc_asm.total) {
		return;
	}

	struct pc_cmd_msg msg;

	msg.len = pc_asm.total;
	memcpy(msg.json, pc_asm.json, pc_asm.total);
	if (k_msgq_put(&pc_cmd_q, &msg, K_NO_WAIT) != 0) {
		/* 队列满时静默丢弃，不能 printk：日志和 KCMD 共用 CDC TX */
	}
	pc_asm.total = 0u;
	pc_asm.got = 0u;
}

/* CMD：4 B [cmd][arg][arg][arg]，写无响应；
 * 0x10/0x11 是近场控制分片：首包 [0x10][total_lo][total_hi][json...]，
 * 续包 [0x11][json...]。0x03 保留为单包直达（短命令/兼容旧客户端）。
 */
static ssize_t cmd_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *p = buf;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len < 2u) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	/* 近场虚拟键鼠：二进制 HID 事件，20 B 内，不经过 PC agent。 */
	if (p[0] == 0x20) { /* mouse: [0x20][buttons][dx][dy][wheel?] */
		if (len < 4u) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		hid_mouse_event(p[1], (int8_t)p[2], (int8_t)p[3],
				len >= 5u ? (int8_t)p[4] : 0);
		return (ssize_t)len;
	}

	if (p[0] == 0x21) { /* key tap: [0x21][mod][usage] */
		if (len < 3u) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		hid_key_event(p[1], p[2]);
		return (ssize_t)len;
	}

	if (p[0] == 0x22) { /* text: [0x22][ascii...] */
		hid_text_event((const char *)&p[1], (uint8_t)(len - 1u));
		return (ssize_t)len;
	}

	if (p[0] == 0x10) { /* 首包 */
		if (len < 3u) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		uint16_t total = (uint16_t)p[1] | ((uint16_t)p[2] << 8);

		if (total == 0u || total >= sizeof(pc_asm.json)) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		pc_asm.total = total;
		pc_asm.got = 0u;
		size_t n = len - 3u;
		if (n > (size_t)(total - pc_asm.got)) {
			n = (size_t)(total - pc_asm.got);
		}
		memcpy(pc_asm.json, &p[3], n);
		pc_asm.got = (uint16_t)n;
		pc_cmd_enqueue();
		return (ssize_t)len;
	}

	if (p[0] == 0x11) { /* 续包 */
		if (pc_asm.total == 0u || pc_asm.got >= pc_asm.total) {
			return (ssize_t)len;
		}
		size_t n = len - 1u;
		if (n > (size_t)(pc_asm.total - pc_asm.got)) {
			n = (size_t)(pc_asm.total - pc_asm.got);
		}
		memcpy(&pc_asm.json[pc_asm.got], &p[1], n);
		pc_asm.got += (uint16_t)n;
		pc_cmd_enqueue();
		return (ssize_t)len;
	}

	if (p[0] == 0x03) { /* 旧单包 */
		if (len - 1u >= sizeof(pc_asm.json)) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		struct pc_cmd_msg msg;

		msg.len = (uint16_t)(len - 1u);
		memcpy(msg.json, &p[1], msg.len);
		if (k_msgq_put(&pc_cmd_q, &msg, K_NO_WAIT) != 0) {
			/* 静默丢弃 */
		}
		return (ssize_t)len;
	}

	switch (p[0]) {
	case 0x01: /* 设置 notify 抽帧间隔 */
		notify_stride = (p[1] == 0u) ? 1u : (uint8_t)MIN(p[1], 10u);
		break;
	case 0x02: /* 是否要 Top3 详情（预留，主帧不变） */
		want_top3 = p[1];
		break;
	default:
		break;
	}

	return (ssize_t)len;
}

BT_GATT_SERVICE_DEFINE(sysmon_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(SYSMON_SVC_UUID)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(SYSMON_TX_UUID),
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(tx_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(SYSMON_CMD_UUID),
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, cmd_write, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(SYSMON_SNAP_UUID),
			       BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, snap_read, NULL, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(SYSMON_ACK_UUID),
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(ack_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* 属性下标：0 服务、1 TX 声明、2 TX 值、3 TX CCC、4 CMD 声明、5 CMD 值、
 * 6 SNAP 声明、7 SNAP 值、8 ACK 声明、9 ACK 值、10 ACK CCC */
#define ATTR_TX_VALUE 2
#define ATTR_ACK_VALUE 9

/* 把 PC agent 的 KACK 行按 MTU 分块 Notify；手机侧按 \n 拼回一行。 */
static void ack_notify_line(const char *line, size_t len)
{
	if (!ack_notify_on || active_conn == NULL) {
		return;
	}

	uint16_t mtu = bt_gatt_get_mtu(active_conn);

	if (mtu < 23u) {
		return;
	}

	size_t chunk = (size_t)mtu - 3u;
	size_t off = 0;

	while (off < len) {
		size_t n = MIN(chunk, len - off);
		int err = bt_gatt_notify(NULL, &sysmon_svc.attrs[ATTR_ACK_VALUE],
					 line + off, n);
		if (err != 0) {
			return;
		}
		off += n;
	}
}

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_UUID128_ALL, svc_uuid128_le, sizeof(svc_uuid128_le)),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, SYSMON_DEV_NAME, sizeof(SYSMON_DEV_NAME) - 1),
};

/* 断开回调里不能直接重开广播：连接对象还没完全释放，bt_le_adv_start 可能
 * 返回 -EALREADY。延后 200 ms 再开，失败再退避重试。 */
static void adv_work_handler(struct k_work *work);

K_WORK_DELAYABLE_DEFINE(adv_work, adv_work_handler);

static int start_adv(void)
{
	return bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
}

static void adv_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	int err = start_adv();

	if (err != 0) {
		k_work_reschedule(&adv_work, K_MSEC(500));
	}
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0u) {
		return;
	}

	active_conn = bt_conn_ref(conn);
	notify_on = false;
	ack_notify_on = false;
	k_work_cancel_delayable(&adv_work);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	if (active_conn != NULL) {
		bt_conn_unref(active_conn);
		active_conn = NULL;
	}
	notify_on = false;
	ack_notify_on = false;
	pc_asm.total = 0u;
	pc_asm.got = 0u;
	k_work_reschedule(&adv_work, K_MSEC(200));
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* ── USB CDC 接收：中断 -> 环形缓冲 -> 线程组帧 ───────────────────── */

RING_BUF_DECLARE(uart_rb, 512);
K_SEM_DEFINE(uart_rx_sem, 0, 1);

static const struct device *cdc = DEVICE_DT_GET(DT_NODELABEL(board_cdc_acm_uart));

static void uart_isr(const struct device *dev, void *user_data)
{
	static uint8_t magic_state;
	ARG_UNUSED(user_data);

	/* Zephyr 4.x：每次中断调用一次 update 做 ACK，然后按 ready 位处理 */
	uart_irq_update(dev);

	if (uart_irq_rx_ready(dev) != 0) {
		uint8_t buf[64];
		int got;

		do {
			got = uart_fifo_read(dev, buf, sizeof(buf));
			if (got > 0) {
				for (int i = 0; i < got; i++) {
					uint8_t b = buf[i];

					/* 后备通道：不依赖 SET_LINE_CODING，CDC 数据里收到
					 * AA 55 DE AD 就请求进 UF2 bootloader。
					 */
					if (b == 0xAA && magic_state == 0) {
						magic_state = 1;
						continue;
					}
					if (b == 0x55 && magic_state == 1) {
						magic_state = 2;
						continue;
					}
					if (b == 0xDE && magic_state == 2) {
						magic_state = 3;
						continue;
					}
					if (b == 0xAD && magic_state == 3) {
						magic_state = 0;
						request_bootloader();
						continue;
					}
					magic_state = 0;
					ring_buf_put(&uart_rb, &b, 1);
				}
			}
		} while (got > 0);

		k_sem_give(&uart_rx_sem);
	}

	if (uart_irq_tx_ready(dev) != 0) {
		uart_irq_tx_disable(dev);
	}
}

/* 96 B 窗口 + 失配后的重同步：丢首字节，在剩余里找下一个 0xA5 */
static uint8_t win[SYSMON_FRAME_LEN];
static size_t win_fill;

/* PC agent 的 KACK 文本行；和 96 B 帧共用 CDC RX，靠首字节区分 */
static char pc_ack_buf[PC_ACK_LINE_MAX];
static size_t pc_ack_len;

static void resync(void)
{
	size_t next;

	if (win_fill <= 1u) {
		win_fill = 0;
		return;
	}

	next = 1u + sysmon_frame_scan(&win[1], win_fill - 1u);
	if (next >= win_fill) {
		win_fill = 0;
		return;
	}

	win_fill -= next;
	memmove(win, &win[next], win_fill);
}

static void publish_frame(const uint8_t frame[SYSMON_FRAME_LEN])
{
	k_mutex_lock(&latest_lock, K_FOREVER);
	memcpy(latest_frame, frame, SYSMON_FRAME_LEN);
	latest_seq8 = frame[2];
	k_mutex_unlock(&latest_lock);

	atomic_inc(&cnt_frames_rx);
	k_sem_give(&frame_sem);
}

static void rx_thread(void *p1, void *p2, void *p3)
{
	uint8_t byte;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&uart_rx_sem, K_FOREVER);

		while (ring_buf_get(&uart_rb, &byte, 1u) == 1u) {
			/* 不在帧中间时，先看是不是 PC agent 的 KACK 行 */
			if (win_fill == 0u && byte != SYSMON_MAGIC) {
				if (byte == 'K' && pc_ack_len == 0u) {
					pc_ack_buf[pc_ack_len++] = (char)byte;
				} else if (pc_ack_len > 0u) {
					if (pc_ack_len < sizeof(pc_ack_buf) - 1u) {
						pc_ack_buf[pc_ack_len++] = (char)byte;
					}
					if (byte == '\n' ||
					    pc_ack_len >= sizeof(pc_ack_buf) - 1u) {
						if (pc_ack_len >= 5u &&
						    memcmp(pc_ack_buf, "KACK ", 5) == 0) {
							ack_notify_line(pc_ack_buf, pc_ack_len);
						}
						pc_ack_len = 0u;
					}
				}
				continue;
			}

			win[win_fill++] = byte;

			if (win_fill < SYSMON_FRAME_LEN) {
				continue;
			}

			if (sysmon_frame_check(win)) {
				publish_frame(win);
				win_fill = 0u;
			} else {
				atomic_inc(&cnt_crc_err);
				resync();
			}
		}
	}
}

K_THREAD_DEFINE(rx_tid, 1024, rx_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(4), 0, 0);

/* ── PC 命令转发线程：BLE 回调只入队，这里才碰 CDC，避免卡住 BT 线程 ── */
static void pc_cmd_thread(void *p1, void *p2, void *p3)
{
	struct pc_cmd_msg msg;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		if (k_msgq_get(&pc_cmd_q, &msg, K_FOREVER) != 0) {
			continue;
		}

		if (!device_is_ready(cdc)) {
			continue;
		}

		const char prefix[] = "KCMD ";
		size_t sent = 0;

		for (size_t i = 0; i < sizeof(prefix) - 1u; i++) {
			uart_poll_out(cdc, prefix[i]);
			if (++sent % 24u == 0u) {
				k_sleep(K_MSEC(2));
			}
		}
		for (size_t i = 0; i < msg.len; i++) {
			uart_poll_out(cdc, msg.json[i]);
			if (++sent % 24u == 0u) {
				k_sleep(K_MSEC(2));
			}
		}
		uart_poll_out(cdc, '\n');
	}
}

K_THREAD_DEFINE(pc_cmd_tid, 1024, pc_cmd_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(6), 0, 0);

/* ── BLE 发送线程：有订阅才发，没订阅整帧丢弃（绝不排队） ─────────── */

static uint8_t frag_buf[SYSMON_FRAG_HDR_LEN + 244];

static void tx_thread(void *p1, void *p2, void *p3)
{
	static uint8_t frame_copy[SYSMON_FRAME_LEN];
	static uint32_t seq;
	uint8_t stride_cnt = 0;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&frame_sem, K_FOREVER);

		k_mutex_lock(&latest_lock, K_FOREVER);
		memcpy(frame_copy, latest_frame, SYSMON_FRAME_LEN);
		k_mutex_unlock(&latest_lock);

		seq = (seq + 1u) & 0xFFu;

		if (!notify_on || active_conn == NULL) {
			atomic_inc(&cnt_no_sub);
			continue;
		}

		if (notify_stride > 1u) {
			stride_cnt = (uint8_t)((stride_cnt + 1u) % notify_stride);
			if (stride_cnt != 0u) {
				continue;
			}
		}

		uint16_t mtu = bt_gatt_get_mtu(active_conn);
		size_t chunk;

		if (mtu < 23u) {
			atomic_inc(&cnt_notify_err);
			continue;
		}
		chunk = (size_t)mtu - 3u - SYSMON_FRAG_HDR_LEN;
		if (chunk > sizeof(frag_buf) - SYSMON_FRAG_HDR_LEN) {
			chunk = sizeof(frag_buf) - SYSMON_FRAG_HDR_LEN;
		}

		uint8_t cnt = sysmon_frag_count(SYSMON_FRAME_LEN, chunk);
		bool failed = false;

		for (uint8_t i = 0; i < cnt; i++) {
			size_t off = (size_t)i * chunk;
			size_t len = MIN(chunk, (size_t)SYSMON_FRAME_LEN - off);
			size_t total = sysmon_frag_pack(latest_seq8, i, cnt, &frame_copy[off], len,
						       frag_buf);
			int err = bt_gatt_notify(NULL, &sysmon_svc.attrs[ATTR_TX_VALUE],
						 frag_buf, total);

			if (err != 0) {
				atomic_inc(&cnt_notify_err);
				failed = true;
				break;
			}
			atomic_inc(&cnt_notify_ok);
		}

		if (failed) {
			/* 静默：CDC TX 与 KCMD/ACK 文本共用，运行期不能打日志 */
		}
	}
}

K_THREAD_DEFINE(tx_tid, 1024, tx_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(5), 0, 0);

/* ── 初始化 ───────────────────────────────────────────────────────── */

static void init_idle_frame(void)
{
	uint8_t *f = latest_frame;

	memset(f, 0, SYSMON_FRAME_LEN);
	f[8] = 0xFF;      /* cpu n/a：手机端显示「等待 PC agent」 */
	f[9] = 1;         /* core_count 至少 1，避免除零 */
	sysmon_frame_seal(f);
}

static void stats_timer(struct k_timer *t)
{
	ARG_UNUSED(t);
	/* 保留统计计数器给调试器/后续接口；运行期不 printk，避免污染 CDC 命令流 */
}

K_TIMER_DEFINE(stats_t, stats_timer, NULL);

/* ── USB 设备实例（新一代栈要求应用自己装配描述符与配置） ─────────── */

#define SYSMON_USBD_VID 0x2FE3u /* Zephyr 默认 VID；正式发布建议申请 pid.codes */
#define SYSMON_USBD_PID 0x0006u

/* 不注册 DFU 功能实例（nice!nano 用的是 Adafruit bootloader，走 UF2 不靠 USB DFU） */
static const char *const usbd_blocklist[] = {
	"dfu_dfu",
	NULL,
};

USBD_DEVICE_DEFINE(sysmon_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   SYSMON_USBD_VID, SYSMON_USBD_PID);

USBD_DESC_LANG_DEFINE(sysmon_lang);
USBD_DESC_MANUFACTURER_DEFINE(sysmon_mfr, "kharon");
USBD_DESC_PRODUCT_DEFINE(sysmon_product, SYSMON_DEV_NAME);
USBD_DESC_CONFIG_DEFINE(sysmon_fs_desc, "FS Configuration");
USBD_CONFIGURATION_DEFINE(sysmon_fs_config, 0, 100, &sysmon_fs_desc);

static void sysmon_usbd_msg_cb(struct usbd_context *const ctx,
			      const struct usbd_msg *msg)
{
	static uint32_t last_dtr_ms;
	static bool last_dtr;
	uint32_t val = 0;
	ARG_UNUSED(ctx);

	if (msg->type == USBD_MSG_CDC_ACM_LINE_CODING) {
		if (uart_line_ctrl_get(msg->dev, UART_LINE_CTRL_BAUD_RATE, &val) == 0 &&
		    val == 1200u) {
			request_bootloader();
		}
		return;
	}

	if (msg->type == USBD_MSG_CDC_ACM_CONTROL_LINE_STATE) {
		if (uart_line_ctrl_get(msg->dev, UART_LINE_CTRL_DTR, &val) != 0) {
			return;
		}

		bool now = val != 0;

		if (now && !last_dtr) {
			uint32_t t = k_uptime_get_32();

			/* 普通终端只拉一次 DTR，不会误触；uf2_touch 会在 400 ms
			 * 内做 low->high->low->high 两次，才进 bootloader。
			 */
			if ((t - last_dtr_ms) < 400u) {
				request_bootloader();
			}
			last_dtr_ms = t;
		}
		last_dtr = now;
		return;
	}
}

static int sysmon_usbd_start(void)
{
	int err;

	err = usbd_add_descriptor(&sysmon_usbd, &sysmon_lang);
	if (err != 0) {
		return err;
	}
	err = usbd_add_descriptor(&sysmon_usbd, &sysmon_mfr);
	if (err != 0) {
		return err;
	}
	err = usbd_add_descriptor(&sysmon_usbd, &sysmon_product);
	if (err != 0) {
		return err;
	}

	err = usbd_add_configuration(&sysmon_usbd, USBD_SPEED_FS, &sysmon_fs_config);
	if (err != 0) {
		return err;
	}

	err = usbd_register_all_classes(&sysmon_usbd, USBD_SPEED_FS, 1, usbd_blocklist);
	if (err != 0) {
		return err;
	}

	/* CDC ACM 是多接口类，按 IAD 语义设置 code triple（否则 Windows 认成未知设备） */
	usbd_device_set_code_triple(&sysmon_usbd, USBD_SPEED_FS,
				    USB_BCC_MISCELLANEOUS, 0x02, 0x01);

	err = usbd_msg_register_cb(&sysmon_usbd, sysmon_usbd_msg_cb);
	if (err != 0) {
		return err;
	}

	err = usbd_init(&sysmon_usbd);
	if (err != 0) {
		return err;
	}

	return usbd_enable(&sysmon_usbd);
}

static int hid_init(void)
{
	int err;

	kbd_dev = DEVICE_DT_GET(DT_NODELABEL(hid_kbd));
	mouse_dev = DEVICE_DT_GET(DT_NODELABEL(hid_mouse));

	if (!device_is_ready(kbd_dev) || !device_is_ready(mouse_dev)) {
		return -ENODEV;
	}

	err = hid_device_register(kbd_dev, kbd_desc, sizeof(kbd_desc), &kbd_ops);
	if (err != 0) {
		return err;
	}
	err = hid_device_register(mouse_dev, mouse_desc, sizeof(mouse_desc), &mouse_ops);
	if (err != 0) {
		return err;
	}
	return 0;
}

int main(void)
{
	k_sem_init(&frame_sem, 0, 1);
	init_idle_frame();

	/* HID 必须在 USB 复合设备注册前挂上，否则 usbd 不会枚举键盘/鼠标接口。 */
	int hid_err = hid_init();

	if (hid_err != 0) {
		printk("[sysmon] HID init failed %d (CDC only)\n", hid_err);
	}

	if (!device_is_ready(cdc)) {
		/* 设备对象在 PRE_KERNEL_1 就注册好了，这里为假基本是 Kconfig 漏了类 */
		printk("[sysmon] CDC ACM not ready — 检查 CONFIG_USBD_CDC_ACM_CLASS\n");
	} else {
		uart_irq_rx_disable(cdc);
		uart_irq_tx_disable(cdc);
		uart_irq_callback_user_data_set(cdc, uart_isr, NULL);
		uart_irq_rx_enable(cdc);
	}

	/* USB 起不来（例如只接电池、无 VBUS）不致命：继续跑 BLE-only */
	int err = sysmon_usbd_start();

	if (err != 0) {
		printk("[sysmon] usbd start failed %d (BLE only)\n", err);
	}

	err = bt_enable(NULL);

	if (err != 0) {
		printk("[sysmon] bt_enable failed %d\n", err);
		return 0;
	}

	err = start_adv();
	if (err != 0) {
		printk("[sysmon] adv start failed %d\n", err);
		return 0;
	}

	printk("\n=== sysmon_bridge 启动 ===\n");
	printk("board: %s\n", CONFIG_BOARD_TARGET);
	printk("name: %s  svc: 6e400001-b5a3-f393-e0a9-e50e24dcca9e\n", SYSMON_DEV_NAME);

	k_timer_start(&stats_t, K_SECONDS(60), K_SECONDS(60));

	return 0;
}

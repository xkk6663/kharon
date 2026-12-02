/*
 * kharon_probe — nice!nano / nRF52840 single-board capability probe
 *
 * This is deliberately a separate application from sysmon_bridge so the
 * verified bridge firmware remains untouched.
 *
 * What is real on one board:
 *   - USB composite: CDC ACM console + boot-protocol keyboard HID + mouse HID
 *   - text command channel on both USB CDC and BLE NUS (NUS writes need pairing)
 *   - BLE observer scan
 *   - battery sense on P0.04 / AIN2
 *   - PWM LED on P0.15
 *   - GPIO output/readback self-test
 *   - I2C bus scan on D2/D3
 *   - SPI transfer probe on D4/D5/D6
 *   - LittleFS on the 32 KiB storage partition
 *   - watchdog setup + feed
 *   - warm reboot and UF2 bootloader entry
 *
 * What is intentionally NOT claimed here because it needs a second node,
 * antenna, or external peripheral: 802.15.4/Thread link, NFC, I2S/PDM audio,
 * BLE multi-connection stress, external QSPI, USB MSC, BLE HID/OTA.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/storage/flash_map.h>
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

#define PROBE_NAME "kharon probe"

#define PROBE_SVC_UUID  BT_UUID_128_ENCODE(0x6e400001, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
#define PROBE_TX_UUID   BT_UUID_128_ENCODE(0x6e400003, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)
#define PROBE_RX_UUID   BT_UUID_128_ENCODE(0x6e400002, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dcca9e)

/* 128-bit UUID, little-endian bytes for the advertising payload. */
static const uint8_t svc_uuid128_le[16] = {
	0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
	0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e,
};

#define ADAFRUIT_UF2_GPREGRET 0x57u

/* ── command input queue: CDC ISR + BLE NUS write callback ───────────── */

K_MSGQ_DEFINE(cmd_byte_q, sizeof(uint8_t), 128, 1);

/* ── HID ─────────────────────────────────────────────────────────────── */

static const struct device *kbd_dev;
static const struct device *mouse_dev;
static const struct device *cdc;
static volatile bool kbd_ready;
static volatile bool mouse_ready;
static volatile bool probe_usb_up;

static uint8_t kbd_report[8] __aligned(4);
static uint8_t mouse_report[4] __aligned(4);

static const uint8_t kbd_desc[] = HID_KEYBOARD_REPORT_DESC();
static const uint8_t mouse_desc[] = HID_MOUSE_REPORT_DESC(2);

static void kbd_iface_ready(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);
	kbd_ready = ready;
	if (probe_usb_up) {
		printk("[probe] keyboard HID %s\n", ready ? "ready" : "down");
	}
}

static void mouse_iface_ready(const struct device *dev, const bool ready)
{
	ARG_UNUSED(dev);
	mouse_ready = ready;
	if (probe_usb_up) {
		printk("[probe] mouse HID %s\n", ready ? "ready" : "down");
	}
}

/* The HID class requires get_report; keyboard also has a boot interface. */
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
	memset(kbd_report, 0, sizeof(kbd_report));
	kbd_report[0] = mod;
	kbd_report[2] = usage;
	(void)kbd_send(kbd_report);
	k_sleep(K_MSEC(50));
	memset(kbd_report, 0, sizeof(kbd_report));
	(void)kbd_send(kbd_report);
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

/* ── BLE state ────────────────────────────────────────────────────────── */

static struct bt_conn *active_conn;
static bool notify_on;
static bool scan_active;

static int start_scan(void);

static void tx_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	notify_on = (value == BT_GATT_CCC_NOTIFY);
	printk("[probe] NUS notify %s\n", notify_on ? "on" : "off");
}

static ssize_t probe_rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			      const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *p = buf;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	for (uint16_t i = 0; i < len; i++) {
		(void)k_msgq_put(&cmd_byte_q, &p[i], K_NO_WAIT);
	}
	return (ssize_t)len;
}

BT_GATT_SERVICE_DEFINE(probe_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(PROBE_SVC_UUID)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(PROBE_TX_UUID),
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(tx_ccc_changed,
		    BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(PROBE_RX_UUID),
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE_ENCRYPT, NULL, probe_rx_write, NULL),
);

#define ATTR_TX_VALUE 2

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_UUID128_ALL, svc_uuid128_le, sizeof(svc_uuid128_le)),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, PROBE_NAME, sizeof(PROBE_NAME) - 1),
};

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
		printk("[probe] re-adv failed %d, retry\n", err);
		k_work_reschedule(&adv_work, K_MSEC(500));
	}
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0u) {
		printk("[probe] connect failed err=%u\n", err);
		return;
	}

	active_conn = bt_conn_ref(conn);
	notify_on = false;
	k_work_cancel_delayable(&adv_work);
	printk("[probe] BLE connected, mtu=%u\n", bt_gatt_get_mtu(conn));

	/* Ask for an encrypted link; NUS write/CCC require it. */
	int sec = bt_conn_set_security(conn, BT_SECURITY_L2);

	if (sec != 0) {
		printk("[probe] security request failed %d\n", sec);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	if (active_conn != NULL) {
		bt_conn_unref(active_conn);
		active_conn = NULL;
	}
	notify_on = false;
	printk("[probe] BLE disconnected, adv again\n");
	k_work_reschedule(&adv_work, K_MSEC(200));
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* ── response: printk + BLE NUS notify ───────────────────────────────── */

/*
 * CDC ACM's virtual UART has a 64-byte current buffer and printk() can
 * outrun the USB transfer. Write directly to the UART only after the
 * host has configured the device and opened the port (DTR), otherwise
 * poll_out() would block while the device is still in USB reset.
 */
static void cdc_write_paced(const char *s)
{
	uint32_t dtr = 0;

	if (!probe_usb_up || cdc == NULL || !device_is_ready(cdc)) {
		return;
	}
	if (uart_line_ctrl_get(cdc, UART_LINE_CTRL_DTR, &dtr) != 0 || dtr == 0) {
		return;
	}

	while (*s != '\0') {
		uart_poll_out(cdc, *s);
		++s;
		k_sleep(K_MSEC(1));
	}
}

static void respond(const char *fmt, ...)
{
	char buf[192];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	cdc_write_paced(buf);
	cdc_write_paced("\n");

	if (active_conn != NULL && notify_on) {
		size_t len = strlen(buf);
		uint16_t mtu = bt_gatt_get_mtu(active_conn);

		if (mtu > 3u && len > (size_t)mtu - 3u) {
			len = (size_t)mtu - 3u;
		}
		(void)bt_gatt_notify(NULL, &probe_svc.attrs[ATTR_TX_VALUE], buf, len);
	}
}

/* ── ADC battery sense: P0.04 / AIN2 ─────────────────────────────────── */

static const struct adc_dt_spec adc_bat =
	ADC_DT_SPEC_GET_BY_IDX(DT_PATH(zephyr_user), 0);

static int battery_read_mv(int32_t *mv)
{
	int32_t raw = 0;
	struct adc_sequence seq = {
		.buffer = &raw,
		.buffer_size = sizeof(raw),
	};
	int err;

	err = adc_sequence_init_dt(&adc_bat, &seq);
	if (err != 0) {
		return err;
	}
	err = adc_read_dt(&adc_bat, &seq);
	if (err != 0) {
		return err;
	}

	int32_t val = raw;

	err = adc_raw_to_millivolts_dt(&adc_bat, &val);
	if (err != 0) {
		return err;
	}
	*mv = val;
	return 0;
}

/* ── PWM LED: P0.15 ──────────────────────────────────────────────────── */

static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(DT_ALIAS(pwm_led0));

static int led_set_pct(int pct)
{
	uint32_t pulse;

	if (pct < 0) {
		pct = 0;
	}
	if (pct > 100) {
		pct = 100;
	}
	pulse = (uint32_t)(((uint64_t)led.period * (uint32_t)pct) / 100u);
	return pwm_set_dt(&led, led.period, pulse);
}

/* ── GPIO readback self-test: D18 / P1.15, no external load ───────────── */

static int gpio_selftest(void)
{
	const struct device *gpio1 = DEVICE_DT_GET(DT_NODELABEL(gpio1));
	int err;

	if (!device_is_ready(gpio1)) {
		return -ENODEV;
	}
	err = gpio_pin_configure(gpio1, 15, GPIO_OUTPUT | GPIO_INPUT);
	if (err != 0) {
		return err;
	}
	err = gpio_pin_set(gpio1, 15, 1);
	if (err != 0) {
		return err;
	}
	k_sleep(K_MSEC(1));
	int high = gpio_pin_get(gpio1, 15);

	err = gpio_pin_set(gpio1, 15, 0);
	if (err != 0) {
		return err;
	}
	k_sleep(K_MSEC(1));
	int low = gpio_pin_get(gpio1, 15);

	return (high == 1 && low == 0) ? 0 : -EIO;
}

/* ── I2C scan: D2/D3 = P0.17/P0.20 ───────────────────────────────────── */

static int i2c_scan(void)
{
	const struct device *i2c0 = DEVICE_DT_GET(DT_NODELABEL(i2c0));
	int found = 0;
	int err;

	if (!device_is_ready(i2c0)) {
		return -ENODEV;
	}
	err = i2c_configure(i2c0, I2C_SPEED_SET(I2C_SPEED_STANDARD));
	if (err != 0) {
		return err;
	}

	for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
		uint8_t dummy = 0;

		err = i2c_write(i2c0, &dummy, 1, addr);
		if (err == 0) {
			respond("[i2c] device at 0x%02x", addr);
			found++;
		}
	}
	return found;
}

/* ── SPI transfer probe: D4/D5/D6 = P0.22/P0.24/P1.00 ────────────────── */

static int spi_probe(void)
{
	const struct device *spi2 = DEVICE_DT_GET(DT_NODELABEL(spi2));
	uint8_t tx[2] = {0x55, 0xAA};
	uint8_t rx[2] = {0x00, 0x00};
	struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	struct spi_config cfg = {
		.frequency = 1000000,
		.operation = SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB,
		.slave = 0,
		.cs = NULL,
	};
	int err;

	if (!device_is_ready(spi2)) {
		return -ENODEV;
	}
	err = spi_transceive(spi2, &cfg, &tx_set, &rx_set);
	if (err != 0) {
		return err;
	}
	respond("[spi] tx=55 AA rx=%02x %02x (MISO floating is expected without a device)",
		rx[0], rx[1]);
	return 0;
}

/* ── LittleFS on storage_partition (32 KiB) ───────────────────────────── */

static struct fs_littlefs lfs_data;
static struct fs_mount_t probe_lfs_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &lfs_data,
	.storage_dev = (void *)FIXED_PARTITION_ID(storage_partition),
	.mnt_point = "/lfs",
};

static bool lfs_mounted;

static int fs_test(void)
{
	struct fs_file_t file;
	char readback[32] = {0};
	int err;

	if (!lfs_mounted) {
		err = fs_mount(&probe_lfs_mnt);
		if (err < 0) {
			return err;
		}
		lfs_mounted = true;
	}

	fs_file_t_init(&file);
	err = fs_open(&file, "/lfs/probe.txt", FS_O_CREATE | FS_O_RDWR);
	if (err != 0) {
		return err;
	}
	err = fs_write(&file, "kharon probe fs ok", 19);
	if (err < 0) {
		(void)fs_close(&file);
		return err;
	}
	err = fs_seek(&file, 0, FS_SEEK_SET);
	if (err != 0) {
		(void)fs_close(&file);
		return err;
	}
	err = fs_read(&file, readback, sizeof(readback) - 1);
	(void)fs_close(&file);
	if (err < 0) {
		return err;
	}

	respond("[fs] /lfs/probe.txt = \"%s\" (%d bytes)", readback, err);
	return 0;
}

/* ── watchdog ────────────────────────────────────────────────────────── */

static const struct device *wdt_dev;
static int wdt_channel = -1;
static bool wdt_ready;

static int wdt_start(void)
{
	struct wdt_timeout_cfg cfg = {
		.window = {
			.min = 0,
			.max = 10000,
		},
		.callback = NULL,
		.flags = WDT_FLAG_RESET_SOC,
	};
	int channel;

	wdt_dev = DEVICE_DT_GET(DT_ALIAS(watchdog0));
	if (!device_is_ready(wdt_dev)) {
		return -ENODEV;
	}
	channel = wdt_install_timeout(wdt_dev, &cfg);
	if (channel < 0) {
		return channel;
	}
	int err = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);

	if (err != 0) {
		return err;
	}
	wdt_channel = channel;
	wdt_ready = true;
	return 0;
}

/* ── 1200 bps / magic sequence -> UF2 bootloader ─────────────────────── */

static void bootloader_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	nrf_power_gpregret_set(NRF_POWER, 0, ADAFRUIT_UF2_GPREGRET);
	sys_reboot(SYS_REBOOT_WARM);
}

K_WORK_DELAYABLE_DEFINE(bootloader_work, bootloader_work_handler);

static void request_bootloader(void)
{
	k_work_reschedule(&bootloader_work, K_MSEC(50));
}

/*
 * USB bring-up failed. Blink the failure step on the blue LED, then
 * automatically reset into the UF2 bootloader so the board can always
 * be recovered without shorting RST/GND. Step 1..8 maps to the calls
 * inside probe_usbd_start(), 9 = CDC device not ready, 10 = HID init.
 */
static void usb_fail_recover(int step)
{
	if (step < 1) {
		step = 1;
	}
	if (step > 10) {
		step = 10;
	}

	for (int round = 0; round < 3; round++) {
		for (int i = 0; i < step; i++) {
			(void)led_set_pct(100);
			k_sleep(K_MSEC(220));
			(void)led_set_pct(0);
			k_sleep(K_MSEC(220));
		}
		k_sleep(K_MSEC(900));
	}

	request_bootloader();
	for (;;) {
		k_sleep(K_SECONDS(1));
	}
}

/* ── USB composite descriptor ────────────────────────────────────────── */

#define PROBE_USBD_VID 0x2FE3u
#define PROBE_USBD_PID 0x0002u

static const char *const usbd_blocklist[] = {
	"dfu_dfu",
	NULL,
};

USBD_DEVICE_DEFINE(probe_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   PROBE_USBD_VID, PROBE_USBD_PID);

USBD_DESC_LANG_DEFINE(probe_lang);
USBD_DESC_MANUFACTURER_DEFINE(probe_mfr, "kharon");
USBD_DESC_PRODUCT_DEFINE(probe_product, PROBE_NAME);
USBD_DESC_CONFIG_DEFINE(probe_fs_desc, "FS Configuration");
USBD_CONFIGURATION_DEFINE(probe_fs_config, 0, 100, &probe_fs_desc);

static void probe_usbd_msg_cb(struct usbd_context *const ctx,
			      const struct usbd_msg *msg)
{
	static uint32_t last_dtr_ms;
	static bool last_dtr;
	uint32_t val = 0;

	ARG_UNUSED(ctx);

	if (msg->type == USBD_MSG_CONFIGURATION) {
		probe_usb_up = msg->status != 0;
		return;
	}

	if (msg->type == USBD_MSG_RESET) {
		probe_usb_up = false;
		return;
	}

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

			if ((t - last_dtr_ms) < 400u) {
				request_bootloader();
			}
			last_dtr_ms = t;
		}
		last_dtr = now;
	}
}

/*
 * Return a negative step number instead of the raw errno so a failed
 * bring-up can be reported by LED blinks without needing USB/logging.
 */
static int probe_usbd_start(void)
{
	int err;

	err = usbd_add_descriptor(&probe_usbd, &probe_lang);
	if (err != 0) {
		return -1;
	}
	err = usbd_add_descriptor(&probe_usbd, &probe_mfr);
	if (err != 0) {
		return -2;
	}
	err = usbd_add_descriptor(&probe_usbd, &probe_product);
	if (err != 0) {
		return -3;
	}

	err = usbd_add_configuration(&probe_usbd, USBD_SPEED_FS, &probe_fs_config);
	if (err != 0) {
		return -4;
	}

	err = usbd_register_all_classes(&probe_usbd, USBD_SPEED_FS, 1, usbd_blocklist);
	if (err != 0) {
		return -5;
	}

	usbd_device_set_code_triple(&probe_usbd, USBD_SPEED_FS,
				    USB_BCC_MISCELLANEOUS, 0x02, 0x01);

	err = usbd_msg_register_cb(&probe_usbd, probe_usbd_msg_cb);
	if (err != 0) {
		return -6;
	}

	err = usbd_init(&probe_usbd);
	if (err != 0) {
		return -7;
	}

	err = usbd_enable(&probe_usbd);
	if (err != 0) {
		return -8;
	}

	return 0;
}

static int probe_usb_reenumerate(void)
{
	int err;

	err = usbd_disable(&probe_usbd);
	if (err != 0) {
		return err;
	}
	k_sleep(K_MSEC(200));
	return usbd_enable(&probe_usbd);
}

/* ── CDC console input ───────────────────────────────────────────────── */

static void uart_isr(const struct device *dev, void *user_data)
{
	static uint8_t magic_state;

	ARG_UNUSED(user_data);

	uart_irq_update(dev);

	if (uart_irq_rx_ready(dev) != 0) {
		uint8_t buf[64];
		int got;

		do {
			got = uart_fifo_read(dev, buf, sizeof(buf));
			if (got > 0) {
				for (int i = 0; i < got; i++) {
					uint8_t b = buf[i];

					/* Backstop for bootloader entry: CDC bytes AA 55 DE AD */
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
					(void)k_msgq_put(&cmd_byte_q, &b, K_NO_WAIT);
				}
			}
		} while (got > 0);
	}

	if (uart_irq_tx_ready(dev) != 0) {
		uart_irq_tx_disable(dev);
	}
}

/* ── command parsing ─────────────────────────────────────────────────── */

static int next_int(const char **s, int *out)
{
	int sign = 1;
	int value = 0;

	while (**s == ' ' || **s == '\t') {
		(*s)++;
	}
	if (**s == '-') {
		sign = -1;
		(*s)++;
	} else if (**s == '+') {
		(*s)++;
	}
	if (**s < '0' || **s > '9') {
		return -EINVAL;
	}
	while (**s >= '0' && **s <= '9') {
		value = value * 10 + (**s - '0');
		(*s)++;
	}
	*out = sign * value;
	return 0;
}

static void hid_type(const char *text)
{
	if (!kbd_ready) {
		respond("[hid] keyboard not ready (host not configured)");
		return;
	}
	int count = 0;

	while (*text != '\0' && count < 48) {
		uint8_t mod = 0;
		uint8_t usage = 0;

		if (!ascii_to_hid(*text, &mod, &usage)) {
			respond("[hid] unsupported char 0x%02x", (uint8_t)*text);
			text++;
			continue;
		}
		kbd_tap(usage, mod);
		text++;
		count++;
	}
	respond("[hid] typed %d chars", count);
}

static void hid_key(int usage)
{
	if (usage < 0 || usage > 0xFF) {
		respond("[hid] usage out of range");
		return;
	}
	kbd_tap((uint8_t)usage, 0);
	respond("[hid] key usage 0x%02x", usage);
}

static void mouse_move(int dx, int dy, int buttons)
{
	if (dx < -127) {
		dx = -127;
	}
	if (dx > 127) {
		dx = 127;
	}
	if (dy < -127) {
		dy = -127;
	}
	if (dy > 127) {
		dy = 127;
	}
	if (buttons < 0) {
		buttons = 0;
	}
	if (buttons > 0x1F) {
		buttons = 0x1F;
	}

	memset(mouse_report, 0, sizeof(mouse_report));
	mouse_report[0] = (uint8_t)buttons;
	mouse_report[1] = (uint8_t)(int8_t)dx;
	mouse_report[2] = (uint8_t)(int8_t)dy;
	mouse_report[3] = 0;
	int err = mouse_send(mouse_report);

	if (err == 0 && buttons != 0) {
		k_sleep(K_MSEC(5));
		memset(mouse_report, 0, sizeof(mouse_report));
		(void)mouse_send(mouse_report);
	}
	respond("[mouse] dx=%d dy=%d btn=0x%02x err=%d", dx, dy, buttons, err);
}

static void cmd_selftest(void)
{
	int32_t mv;
	int err;

	respond("[selftest] start");
	err = led_set_pct(20);
	respond("[led] 20%% -> %d", err);

	err = gpio_selftest();
	respond("[gpio] D18/P1.15 readback -> %s (%d)", err == 0 ? "OK" : "FAIL", err);

	err = battery_read_mv(&mv);
	if (err == 0) {
		respond("[bat] ADC=%ld mV (P0.04/AIN2, divider not calibrated)",
			(long)mv);
	} else {
		respond("[bat] read failed %d", err);
	}

	int found = i2c_scan();
	if (found < 0) {
		respond("[i2c] scan failed %d", found);
	} else {
		respond("[i2c] scan done, %d device(s)", found);
	}

	err = spi_probe();
	if (err != 0) {
		respond("[spi] probe failed %d", err);
	}

	err = fs_test();
	if (err != 0) {
		respond("[fs] failed %d", err);
	}

	respond("[selftest] done");
}

static void dispatch_line(char *line)
{
	const char *p;

	if (strcmp(line, "HELP") == 0) {
		respond("commands: HELP STATUS INFO BAT LED <pct> GPIO I2C SPI FS WD SCAN SELFTEST USB RESET REBOOT BOOT HID TEXT <ascii> HID KEY <usage> MOUSE <dx> <dy> [buttons]");
		return;
	}
	if (strcmp(line, "STATUS") == 0) {
		int32_t mv = 0;
		int err = battery_read_mv(&mv);

		respond("[status] board=%s ble=%s notify=%s kbd=%s mouse=%s scan=%s bat=%s",
			CONFIG_BOARD_TARGET,
			active_conn != NULL ? "connected" : "advertising",
			notify_on ? "on" : "off",
			kbd_ready ? "ready" : "down",
			mouse_ready ? "ready" : "down",
			scan_active ? "on" : "off",
			(err == 0) ? "ok" : "err");
		if (err == 0) {
			respond("[status] battery ADC=%ld mV", (long)mv);
		}
		return;
	}
	if (strcmp(line, "INFO") == 0) {
		respond("[info] nRF52840 64MHz 1MB flash 256KB RAM; USB FS device; BLE 5; 802.15.4; NFC-A; ADC/I2C/SPI/PWM/I2S/PDM/QSPI/WDT");
		return;
	}
	if (strncmp(line, "LED ", 4) == 0) {
		p = line + 4;
		int pct;
		if (next_int(&p, &pct) != 0) {
			respond("[led] usage: LED <0..100>");
			return;
		}
		int err = led_set_pct(pct);
		respond("[led] %d%% -> %d", pct, err);
		return;
	}
	if (strcmp(line, "BAT") == 0) {
		int32_t mv;
		int err = battery_read_mv(&mv);
		if (err == 0) {
			respond("[bat] ADC=%ld mV (P0.04/AIN2, divider not calibrated)",
				(long)mv);
		} else {
			respond("[bat] read failed %d", err);
		}
		return;
	}
	if (strcmp(line, "GPIO") == 0) {
		int err = gpio_selftest();
		respond("[gpio] D18/P1.15 readback -> %s (%d)", err == 0 ? "OK" : "FAIL", err);
		return;
	}
	if (strcmp(line, "I2C") == 0) {
		int found = i2c_scan();
		if (found < 0) {
			respond("[i2c] scan failed %d", found);
		} else {
			respond("[i2c] scan done, %d device(s)", found);
		}
		return;
	}
	if (strcmp(line, "SPI") == 0) {
		int err = spi_probe();
		if (err != 0) {
			respond("[spi] probe failed %d", err);
		}
		return;
	}
	if (strcmp(line, "FS") == 0) {
		int err = fs_test();
		if (err != 0) {
			respond("[fs] failed %d", err);
		}
		return;
	}
	if (strcmp(line, "WD") == 0) {
		if (wdt_ready) {
			respond("[wd] already running, fed by command thread every <=1s");
			return;
		}
		int err = wdt_start();
		respond("[wd] start -> %d", err);
		return;
	}
	if (strcmp(line, "SCAN") == 0) {
		if (scan_active) {
			respond("[scan] already scanning");
			return;
		}
		int err = start_scan();
		respond("[scan] start -> %d (5 s window)", err);
		return;
	}
	if (strcmp(line, "SELFTEST") == 0) {
		cmd_selftest();
		return;
	}
	if (strcmp(line, "USB RESET") == 0 || strcmp(line, "USB") == 0) {
		respond("[usb] disable/enable to force host re-enumeration");
		(void)k_sleep(K_MSEC(50));
		(void)probe_usb_reenumerate();
		return;
	}
	if (strcmp(line, "REBOOT") == 0) {
		respond("[reboot] warm reboot");
		(void)k_sleep(K_MSEC(50));
		sys_reboot(SYS_REBOOT_WARM);
		return;
	}
	if (strcmp(line, "BOOT") == 0) {
		respond("[boot] entering UF2 bootloader");
		request_bootloader();
		return;
	}
	if (strncmp(line, "HID TEXT", 8) == 0) {
		p = line + 8;
		while (*p == ' ') {
			p++;
		}
		hid_type(p);
		return;
	}
	if (strncmp(line, "HID KEY ", 8) == 0) {
		p = line + 8;
		int usage;
		if (next_int(&p, &usage) != 0) {
			respond("[hid] usage: HID KEY <usage>");
			return;
		}
		hid_key(usage);
		return;
	}
	if (strncmp(line, "MOUSE ", 6) == 0) {
		p = line + 6;
		int dx, dy, buttons = 0;
		if (next_int(&p, &dx) != 0 || next_int(&p, &dy) != 0) {
			respond("[mouse] usage: MOUSE <dx> <dy> [buttons]");
			return;
		}
		(void)next_int(&p, &buttons);
		mouse_move(dx, dy, buttons);
		return;
	}
	if (strcmp(line, "HID") == 0 || strcmp(line, "MOUSE") == 0) {
		respond("usage: HID TEXT <ascii> | HID KEY <usage> | MOUSE <dx> <dy> [buttons]");
		return;
	}
	if (line[0] != '\0') {
		respond("[cmd] unknown: %s", line);
	}
}

/* Need a scan callback even when using BT_LE_SCAN_PASSIVE. */
static bool scan_name_cb(struct bt_data *data, void *user_data)
{
	char *name = user_data;

	if (data->type == BT_DATA_NAME_COMPLETE || data->type == BT_DATA_NAME_SHORTENED) {
		size_t n = MIN((size_t)data->data_len, 31u);

		memcpy(name, data->data, n);
		name[n] = '\0';
	}
	return true;
}

static void scan_cb(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
		    struct net_buf_simple *ad)
{
	char addr_str[BT_ADDR_LE_STR_LEN];
	char name[32] = {0};

	bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
	(void)bt_data_parse(ad, scan_name_cb, name);
	printk("[scan] %s rssi=%d type=%u name=%s\n", addr_str, rssi, type, name);
}

static void scan_stop_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)bt_le_scan_stop();
	scan_active = false;
	respond("[scan] stopped");
}

K_WORK_DELAYABLE_DEFINE(scan_stop_work, scan_stop_work_handler);

static int start_scan(void)
{
	int err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, scan_cb);

	if (err == 0) {
		scan_active = true;
		k_work_reschedule(&scan_stop_work, K_SECONDS(5));
	}
	return err;
}

/* ── command thread ──────────────────────────────────────────────────── */

static void cmd_thread(void *p1, void *p2, void *p3)
{
	char line[128];
	size_t len = 0;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		uint8_t b;
		int ret = k_msgq_get(&cmd_byte_q, &b, K_MSEC(1000));

		if (wdt_ready) {
			(void)wdt_feed(wdt_dev, wdt_channel);
		}

		if (ret != 0) {
			continue;
		}

		if (b == '\r' || b == '\n') {
			if (len > 0u) {
				line[len] = '\0';
				dispatch_line(line);
				len = 0u;
			}
			continue;
		}

		if (b == 0x08u || b == 0x7Fu) {
			if (len > 0u) {
				len--;
			}
			continue;
		}

		if (b >= 0x20u && b < 0x7Fu && len < sizeof(line) - 1u) {
			line[len++] = (char)b;
		}
	}
}

K_THREAD_DEFINE(cmd_tid, 2048, cmd_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(6), 0, 0);

/* ── main ────────────────────────────────────────────────────────────── */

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
	int err;

	/*
	 * Do not printk() before USB is configured: the console backend is
	 * board_cdc_acm_uart, and its poll_out() blocks until a host reads it.
	 * Any early log would therefore kill USB enumeration.
	 */

	/* ADC is optional at boot: USB-powered board may not have a battery. */
	if (device_is_ready(adc_bat.dev)) {
		(void)adc_channel_setup_dt(&adc_bat);
	}

	err = hid_init();
	if (err != 0) {
		usb_fail_recover(10);
	}

	cdc = DEVICE_DT_GET(DT_NODELABEL(board_cdc_acm_uart));
	if (!device_is_ready(cdc)) {
		usb_fail_recover(9);
	}

	/* USB must be up before touching the CDC virtual UART IRQ. */
	err = probe_usbd_start();
	if (err != 0) {
		usb_fail_recover(-err);
	}

	uart_irq_rx_disable(cdc);
	uart_irq_tx_disable(cdc);
	uart_irq_callback_user_data_set(cdc, uart_isr, NULL);
	uart_irq_rx_enable(cdc);

	err = bt_enable(NULL);
	if (err != 0) {
		respond("[probe] bt_enable failed %d", err);
		return 0;
	}

	err = start_adv();
	if (err != 0) {
		respond("[probe] adv start failed %d", err);
	}

	err = start_scan();
	if (err != 0) {
		respond("[probe] initial BLE scan start failed %d", err);
	}

	(void)led_set_pct(10);

	respond("=== kharon_probe start ===");
	respond("board: %s", CONFIG_BOARD_TARGET);
	respond("USB: 2FE3:0002  CDC console + boot keyboard + mouse");
	respond("BLE: %s  NUS 6e400001/2/3  (NUS writes require pairing)", PROBE_NAME);
	respond("type HELP for commands");

	return 0;
}

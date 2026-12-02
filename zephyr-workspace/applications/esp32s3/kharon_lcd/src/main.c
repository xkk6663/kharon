/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * kharon_lcd —— ESP32-S3 N16R8
 *   显示 : 1.69" 240x280 IPS(ST7789V, 4-line SPI) + CST816S 触摸
 *   灯   : IO48 单颗 WS2812（由 portal 的 led_status 独占，按链路状态呼吸）
 *          IO8  八颗 WS2812（本文件独占，彩虹 + 亮度）
 *   键   : IO45 切换 IO48 状态灯（面板不再用 IO45 当 reset，见 overlay）
 *          IO14 切换 IO8 八颗灯
 *          IO19 / IO20 亮度 -/+，仅在 CONFIG_KHARON_LCD_KEYS=y 时接管（这两脚是 USB D-/D+）
 *   网络 : s3_wifi_portal 全量叠加（APSTA + 配网页 + HTTP/OTA + 云接口）
 *
 * 三个必须守住的顺序/所有权：
 *   1) IO45 是纯按键（面板复位走 ST7789 的 SWRESET 命令，overlay 里没有 reset-gpios），
 *      led_ctrl 自己那份 sw0 轮询已在 main 启动时永久让位，避免一次按下被两边各 toggle 一次。
 *   2) IO48 只能有一个 owner：led_status 的 25 fps 线程。本文件不再写这颗灯。
 *   3) 非 LVGL 线程不许碰 lv_* API：键/网络线程只改 atomic，刷新统一由 ui_timer 做。
 *      OTA 写 flash 期间 PSRAM 不可访问，用 lvgl_timer_handler_pause() 停掉渲染。
 */
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/http/server.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/logging/log.h>

#include <esp_psram.h>
#include <lvgl.h>
#include <lvgl_zephyr.h>

#include "breath_sync.h"
#include "portal_cfg.h"
#include "wifi_scan.h"
#include "wifi_link.h"
#include "portal_ap.h"
#include "time_sync.h"
#include "netcheck.h"
#include "led_status.h"
#include "led_ctrl.h"
#include "led_engine.h"
#include "cloud_mqtt.h"
#include "dns_hijack.h"
#include "selftest.h"
#include "cred.h"
#include "ops.h"
#include "ota.h"
#include "ota_cloud.h"
#include "cloud_ops.h"

LOG_MODULE_REGISTER(kharon_lcd, LOG_LEVEL_INF);

/* ---- 系统堆余量取证 ------------------------------------------------------------
 * modules/hal/espressif/components/esp_wifi/esp32/esp_adapter.c:85 的
 * "memory allocation failed" 是 wifi_malloc/calloc 从 k_malloc 拿到 NULL 时打的，
 * 也就是 CONFIG_HEAP_MEM_POOL_SIZE 这块系统堆被吃干了。以前只在真机上"连不上"
 * 时才看得到，看不到余量趋势（是稳态不足还是逐包泄漏）。
 * _system_heap 是 kernel/mempool.c:86 的 K_HEAP_DEFINE，外部可见。
 */
extern struct k_heap _system_heap;

static int system_heap_free(void)
{
#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS)
	struct sys_memory_stats st;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &st) == 0) {
		return (int)st.free_bytes;
	}
#endif
	return -1;
}

#define KEY_POLL_MS         15
#define KEY_DEBOUNCE_CNT    3
#define UI_REFRESH_MS       300
#define HEARTBEAT_MS        30000
#define KEYS_ARM_DELAY_MS   3000
/* 2048 不够：Xtensa 上中断跑在当前线程的栈上，心跳里那条长 format 叠加
 * Wi-Fi/DHCP 中断嵌套会踩穿（led_status 那边有过同样的事故记录）。 */
#define SUPERVISOR_STACK    4096

/* ---------------- 设备 ---------------- */

static const struct device *const display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static const struct device *const dbi_dev = DEVICE_DT_GET(DT_NODELABEL(kh_dbi));
static const struct gpio_dt_spec bl_gpio = GPIO_DT_SPEC_GET(DT_NODELABEL(lcd_bl), gpios);

static const struct gpio_dt_spec key_rgb48 = GPIO_DT_SPEC_GET(DT_NODELABEL(key_rgb48), gpios);
static const struct gpio_dt_spec key_led8 = GPIO_DT_SPEC_GET(DT_NODELABEL(key_led8), gpios);
static const struct gpio_dt_spec key_dim = GPIO_DT_SPEC_GET(DT_NODELABEL(key_dim), gpios);
static const struct gpio_dt_spec key_bright = GPIO_DT_SPEC_GET(DT_NODELABEL(key_bright), gpios);

/* ---------------- 状态 ---------------- */

static atomic_t panel_fixup = ATOMIC_INIT(0);
/* OTA 写 flash 期间挂起 LVGL timer handler（避免在 PSRAM 不可访问窗口里渲染） */
static atomic_t lvgl_paused = ATOMIC_INIT(0);

/* ---------------- 面板 ---------------- */

/*
 * 面板自检/擦黑用 8 行条带（240*8*2 = 3,840 B，留在内部 RAM：
 * 它只在启动自检和 IO45 复位后用，没必要占 PSRAM 带宽）。
 */
#define BAND_H 8
static uint16_t panel_band[240 * BAND_H];

static int panel_fill(uint16_t color)
{
	for (size_t i = 0; i < ARRAY_SIZE(panel_band); i++) {
		panel_band[i] = color;
	}

	struct display_buffer_descriptor desc = {
		.buf_size = sizeof(panel_band),
		.width = 240,
		.height = BAND_H,
		.pitch = 240,
	};

	int rc = 0;

	for (int y = 0; y < 280; y += BAND_H) {
		rc = display_write(display_dev, 0, y, &desc, panel_band);
		if (rc != 0) {
			break;
		}
	}

	return rc;
}

/*
 * IO45 同时是 LCD_RST：按下时面板被硬复位（ST7789 回到 sleep-in + 默认寄存器），
 * 松开后必须重放一遍最小初始化序列，否则屏会一直黑着。
 */
static void panel_reinit(void)
{
	uint8_t colmod = 0x55;	/* RGB565 */
	uint8_t madctl = 0xC0;	/* MY|MX，与 overlay 的 mdac 一致 */
	static const struct mipi_dbi_config dbi_cfg =
		MIPI_DBI_CONFIG_DT(DT_NODELABEL(lcd), 0, 0);

	mipi_dbi_command_write(dbi_dev, &dbi_cfg, 0x01, NULL, 0);	/* SWRESET */
	k_sleep(K_MSEC(120));
	mipi_dbi_command_write(dbi_dev, &dbi_cfg, 0x11, NULL, 0);	/* SLPOUT */
	k_sleep(K_MSEC(120));
	mipi_dbi_command_write(dbi_dev, &dbi_cfg, 0x3A, &colmod, 1);	/* COLMOD */
	mipi_dbi_command_write(dbi_dev, &dbi_cfg, 0x36, &madctl, 1);	/* MADCTL */
	mipi_dbi_command_write(dbi_dev, &dbi_cfg, 0x21, NULL, 0);	/* INVON */
	mipi_dbi_command_write(dbi_dev, &dbi_cfg, 0x29, NULL, 0);	/* DISPON */

	LOG_INF("panel reinit done (IO45 released)");
}

/* ---------------- 界面 ---------------- */

static lv_obj_t *lbl_link;
static lv_obj_t *lbl_ip;
static lv_obj_t *lbl_strip;
static lv_obj_t *bar_strip;
static lv_obj_t *lbl_ota;
static lv_obj_t *btn_rgb48;
static lv_obj_t *lbl_uptime;

static const char *link_state_text(void)
{
	switch (link_state()) {
	case LINK_CONNECTED:
		return "LINK  connected";
	case LINK_CONNECTING:
		return "LINK  connecting";
	default:
		return "LINK  offline";
	}
}

static void ui_refresh(void)
{
	if (lbl_link == NULL) {
		return;
	}

	lv_label_set_text_fmt(lbl_link, "%s  rssi %d  reconn %u",
			      link_state_text(), (int)wifi_rssi(),
			      (unsigned int)link_reconnects());

	const char *ip = link_ip();
	int ap_n = ap_client_count();

	/* 面板上必须能直接看出"有没有别人连上我的热点"：手机连 AP 时 STA 仍然是 offline，
	 * 只看 STA 会误判成"配网没生效"。 */
	lv_label_set_text_fmt(lbl_ip, "STA %s   AP %s  %d cli",
			      (ip != NULL && ip[0] != '\0') ? ip : "-", AP_IP, ap_n);

	lv_label_set_text_fmt(lbl_strip, "IO8 8xWS2812  %s  %s  bright %d%%",
			      led_engine_get_power() ? "ON" : "OFF",
			      led_engine_mode_name(), led_engine_get_bright());
	lv_bar_set_value(bar_strip, led_engine_get_bright(), LV_ANIM_ON);

	lv_label_set_text_fmt(lbl_ota, "IO48 statusLED %s   OTA %s",
			      led_ctrl_is_on() ? "ON" : "OFF",
			      ota_is_active() ? "ACTIVE" : "idle");
	lv_obj_set_style_bg_color(btn_rgb48,
				  led_ctrl_is_on() ? lv_color_hex(0x1F6F3F)
						   : lv_color_hex(0x303846),
				  LV_PART_MAIN);

	lv_label_set_text_fmt(lbl_uptime, "uptime %u s  v%u  %s.local",
			      k_uptime_get_32() / 1000, ota_running_version(),
			      CONFIG_NET_HOSTNAME);
}

static void ui_timer_cb(lv_timer_t *timer)
{
	ARG_UNUSED(timer);

	/* IO45 松开后面板刚复位：在 LVGL 线程里补初始化，避免和渲染抢 SPI */
	if (atomic_get(&panel_fixup)) {
		atomic_set(&panel_fixup, 0);
		panel_reinit();
		(void)panel_fill(0x0000);
		lv_obj_invalidate(lv_screen_active());
	}

	ui_refresh();
}

static void btn_rgb48_cb(lv_event_t *e)
{
	ARG_UNUSED(e);
	led_ctrl_toggle();
	ui_refresh();
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
			    lv_color_t color)
{
	lv_obj_t *lbl = lv_label_create(parent);

	lv_label_set_text(lbl, text);
	lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(lbl, color, LV_PART_MAIN);

	return lbl;
}

static void ui_build(void)
{
	lv_obj_t *scr = lv_screen_active();
	lv_obj_t *hdr;

	if (scr == NULL) {
		LOG_ERR("no LVGL screen (LVGL init failed?)");
		return;
	}

	lv_obj_set_style_bg_color(scr, lv_color_hex(0x0B1020), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);

	/* 顶部标题条 */
	hdr = lv_obj_create(scr);
	lv_obj_set_size(hdr, 240, 84);
	lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 0);
	lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_color(hdr, lv_color_hex(0x14395E), LV_PART_MAIN);
	lv_obj_set_style_bg_grad_color(hdr, lv_color_hex(0x0E2440), LV_PART_MAIN);
	lv_obj_set_style_bg_grad_dir(hdr, LV_GRAD_DIR_VER, LV_PART_MAIN);
	lv_obj_set_style_border_width(hdr, 0, LV_PART_MAIN);
	lv_obj_set_style_radius(hdr, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(hdr, 10, LV_PART_MAIN);

	make_label(hdr, "KHARON LCD", &lv_font_montserrat_28, lv_color_hex(0xFFFFFF));
	lv_obj_align(lv_obj_get_child(hdr, 0), LV_ALIGN_TOP_LEFT, 0, 4);

	make_label(hdr, "ESP32-S3  ST7789V  240x280", &lv_font_montserrat_14,
		   lv_color_hex(0x9FC6EB));
	lv_obj_align(lv_obj_get_child(hdr, 1), LV_ALIGN_BOTTOM_LEFT, 0, -2);

	/* 链路状态 */
	lbl_link = make_label(scr, "", &lv_font_montserrat_14, lv_color_hex(0xE6EDF3));
	lv_obj_align(lbl_link, LV_ALIGN_TOP_MID, 0, 94);

	lbl_ip = make_label(scr, "", &lv_font_montserrat_14, lv_color_hex(0x7C8A9A));
	lv_obj_align(lbl_ip, LV_ALIGN_TOP_MID, 0, 114);

	/* IO8 八颗灯串 */
	lbl_strip = make_label(scr, "", &lv_font_montserrat_14, lv_color_hex(0xE6EDF3));
	lv_obj_align(lbl_strip, LV_ALIGN_TOP_MID, 0, 138);

	bar_strip = lv_bar_create(scr);
	lv_obj_set_size(bar_strip, 200, 16);
	lv_obj_align(bar_strip, LV_ALIGN_TOP_MID, 0, 164);
	lv_bar_set_range(bar_strip, 0, 100);
	lv_obj_set_style_bg_color(bar_strip, lv_color_hex(0x1B2432), LV_PART_MAIN);
	lv_obj_set_style_bg_color(bar_strip, lv_color_hex(0x2F9E6B), LV_PART_INDICATOR);
	lv_obj_set_style_radius(bar_strip, 8, LV_PART_MAIN);
	lv_obj_set_style_radius(bar_strip, 8, LV_PART_INDICATOR);

	/* IO48 状态灯 + OTA */
	lbl_ota = make_label(scr, "", &lv_font_montserrat_14, lv_color_hex(0xE6EDF3));
	lv_obj_align(lbl_ota, LV_ALIGN_TOP_MID, 0, 190);

	btn_rgb48 = lv_button_create(scr);
	lv_obj_set_size(btn_rgb48, 168, 40);
	lv_obj_align(btn_rgb48, LV_ALIGN_TOP_MID, 0, 214);
	lv_obj_set_style_radius(btn_rgb48, 10, LV_PART_MAIN);
	lv_obj_set_style_bg_color(btn_rgb48, lv_color_hex(0x1F6F3F), LV_PART_MAIN);
	lv_obj_add_event_cb(btn_rgb48, btn_rgb48_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *btn_lbl = make_label(btn_rgb48, "TOGGLE STATUS LED", &lv_font_montserrat_14,
				       lv_color_hex(0xFFFFFF));

	lv_obj_center(btn_lbl);

	lbl_uptime = make_label(scr, "", &lv_font_montserrat_14, lv_color_hex(0x7C8A9A));
	lv_obj_align(lbl_uptime, LV_ALIGN_BOTTOM_MID, 0, -6);

	ui_refresh();
	lv_timer_create(ui_timer_cb, UI_REFRESH_MS, NULL);
}

/* ---------------- 硬件自检 ---------------- */

static void touch_probe(void)
{
	const struct device *i2c = DEVICE_DT_GET(DT_BUS(DT_NODELABEL(cst816s)));

	if (!device_is_ready(i2c)) {
		LOG_ERR("touch probe: i2c bus not ready");
		return;
	}

	uint8_t reg = 0xA7;	/* CST816S chip id 寄存器 */
	uint8_t id = 0;
	int rc = i2c_write_read(i2c, 0x15, &reg, 1, &id, 1);

	if (rc == 0) {
		LOG_INF("touch probe OK: cst816s chip id = 0x%02x", id);
	} else {
		LOG_ERR("touch probe FAILED rc=%d (模组没供电 / TP_RST 悬空 / I2C 走线不通)", rc);
	}
}

/* ---------------- 按键 ---------------- */

struct key_ctx {
	const struct gpio_dt_spec *spec;
	bool stable_down;
	uint8_t cnt;
	void (*on_down)(void);
	void (*on_up)(void);
	const char *name;
};

/* IO45：按键。面板节点没有 reset-gpios（复位走 ST7789 的 SWRESET 命令），
 * 所以 IO45 是纯按键，只由本线程处理。
 * led_ctrl 里那份 sw0 轮询由 main 启动时 led_ctrl_key_disable() 永久让位，
 * 否则同一次按下会被两边各 toggle 一次（按一下等于没按）。 */
static void key_rgb48_down(void)
{
	LOG_INF("IO45 pressed -> toggle IO48 status LED");
	led_ctrl_toggle();
}

static void key_rgb48_up(void)
{
	/* IO45 已不参与面板复位，松开不需要重放初始化；保留空实现只为结构对称，
	 * 避免"按下切换灯 + 松开再刷一次屏"造成肉眼可见的闪一下。 */
}

static void key_led8_down(void)
{
	bool on = !led_engine_get_power();

	led_engine_set_power(on);
	LOG_INF("IO14 pressed -> 8xLED %s", on ? "on" : "off");
}

static void key_dim_down(void)
{
	int lvl = led_engine_get_bright();

	if (lvl > 0) {
		led_engine_set_bright(lvl - 5);
		LOG_INF("IO19 pressed -> bright %d%%", lvl - 5);
	}
}

static void key_bright_down(void)
{
	int lvl = led_engine_get_bright();

	if (lvl < 100) {
		led_engine_set_bright(lvl + 5);
		LOG_INF("IO20 pressed -> bright %d%%", lvl + 5);
	}
}

static struct key_ctx keys[] = {
	{ .spec = &key_rgb48, .on_down = key_rgb48_down, .on_up = key_rgb48_up,
	  .name = "IO45" },
	{ .spec = &key_led8, .on_down = key_led8_down, .name = "IO14" },
	{ .spec = &key_dim, .on_down = key_dim_down, .name = "IO19" },
	{ .spec = &key_bright, .on_down = key_bright_down, .name = "IO20" },
};

static bool keys_ready;

/* IO45 + IO14 常驻可用（这两颗与 USB 无关）；
 * IO19 / IO20 是原生 USB 的 D-/D+，只有 CONFIG_KHARON_LCD_KEYS=y 时才接管。 */
#define KEYS_ALWAYS 2u

static size_t keys_count(void)
{
	return IS_ENABLED(CONFIG_KHARON_LCD_KEYS) ? ARRAY_SIZE(keys) : KEYS_ALWAYS;
}

static int keys_init(void)
{
	size_t n = keys_count();
	int rc;

	for (size_t i = 0; i < n; i++) {
		if (!gpio_is_ready_dt(keys[i].spec)) {
			LOG_ERR("%s gpio not ready", keys[i].name);
			return -ENODEV;
		}

		rc = gpio_pin_configure_dt(keys[i].spec, GPIO_INPUT);
		if (rc != 0) {
			LOG_ERR("%s configure failed (%d)", keys[i].name, rc);
			return rc;
		}

		keys[i].stable_down = gpio_pin_get_dt(keys[i].spec) > 0;
		keys[i].cnt = 0;
	}

	keys_ready = true;
	LOG_INF("keys armed: %u/%u (IO45+IO14 always, IO19/IO20=%s)",
		(unsigned int)n, (unsigned int)ARRAY_SIZE(keys),
		IS_ENABLED(CONFIG_KHARON_LCD_KEYS) ? "on" : "off");

	return 0;
}

static void keys_poll(void)
{
	size_t n = keys_count();

	for (size_t i = 0; i < n; i++) {
		bool down = gpio_pin_get_dt(keys[i].spec) > 0;

		if (down == keys[i].stable_down) {
			keys[i].cnt = 0;
			continue;
		}

		if (++keys[i].cnt < KEY_DEBOUNCE_CNT) {
			continue;
		}

		keys[i].cnt = 0;
		keys[i].stable_down = down;

		if (down && keys[i].on_down != NULL) {
			keys[i].on_down();
		}
		if (!down && keys[i].on_up != NULL) {
			keys[i].on_up();
		}
	}
}

/* ---------------- 网络事件编排（照搬 portal 的分派语义） ---------------- */

static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

static void wifi_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			       struct net_if *iface)
{
	switch (event) {
	case NET_EVENT_WIFI_SCAN_RESULT:
		scan_cache_add((const struct wifi_scan_result *)cb->info);
		break;

	case NET_EVENT_WIFI_SCAN_DONE:
		scan_event_done();
		break;

	case NET_EVENT_WIFI_CONNECT_RESULT: {
		const struct wifi_status *st = (const struct wifi_status *)cb->info;

		link_ev_connect_result(st ? st->status : 0);
		break;
	}

	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		link_ev_disconnect_result((const struct wifi_status *)cb->info);
		break;

	case NET_EVENT_WIFI_AP_ENABLE_RESULT:
		LOG_INF("SoftAP \"%s\" is up, join it and open http://%s.local/", AP_SSID,
			CONFIG_NET_HOSTNAME);
		ap_ev_enabled(iface);
		break;

	case NET_EVENT_WIFI_AP_STA_CONNECTED:
		ap_ev_client_add((const struct wifi_ap_sta_info *)cb->info);
		break;

	case NET_EVENT_WIFI_AP_STA_DISCONNECTED:
		ap_ev_client_remove((const struct wifi_ap_sta_info *)cb->info);
		break;

	default:
		break;
	}
}

static void ipv4_event_handler(struct net_mgmt_event_callback *cb, uint64_t event,
			       struct net_if *iface)
{
	if (event != NET_EVENT_IPV4_ADDR_ADD || iface != link_sta_iface()) {
		return;
	}

	const struct in_addr *addr = (const struct in_addr *)cb->info;

	if (addr == NULL) {
		return;
	}

	link_ev_got_ip(iface, addr);

	/* 局域网侧身份自检：连自己的 STA 地址，期望响应头 X-Portal-Scope: dev */
	http_self_test_scope(link_ip(), "dev");

	{
		char path[96];

		snprintf(path, sizeof(path), "/api/ota/slots?k=%s", ops_auth_pw());
		http_self_test_host(link_ip(), path);
		snprintf(path, sizeof(path), "/api/drops?k=%s", ops_auth_pw());
		http_self_test_host(link_ip(), path);
	}

	/* AP/STA 同时在线时默认 iface 可能是 AP；SNTP/http_client 按默认接口出网 */
	net_if_set_default(iface);

	char gw[NET_IPV4_ADDR_LEN] = "";

	ensure_default_route(iface, link_ip(), gw, sizeof(gw));
	link_set_gw(gw);

	start_net_services();
}

/* ---------------- 监督线程：按键 / 心跳 / LVGL 暂停 ---------------- */

static void supervisor_thread(void *a, void *b, void *c)
{
	uint32_t next_hb = k_uptime_get_32() + HEARTBEAT_MS;
	uint32_t frames = 0;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	if (keys_init() != 0) {
		LOG_ERR("keys init failed, IO45 will not recover the panel");
	}

	while (true) {
		keys_poll();

		/* OTA 正在写 slot1：PSRAM 与 flash 共用 MSPI，写窗口内访问 PSRAM 会挂。
		 * 挂起/恢复 LVGL 的 timer handler，UI 停在最后一帧。 */
		bool ota_on = ota_is_active();

		if (ota_on && !atomic_get(&lvgl_paused)) {
			lvgl_timer_handler_pause();
			atomic_set(&lvgl_paused, 1);
			LOG_WRN("LVGL paused for OTA flash writes");
		} else if (!ota_on && atomic_get(&lvgl_paused)) {
			atomic_set(&lvgl_paused, 0);
			lvgl_timer_handler_resume();
			LOG_INF("LVGL resumed");
		}

		uint32_t now_ms = k_uptime_get_32();

		if ((int32_t)(now_ms - next_hb) >= 0) {
			next_hb = now_ms + HEARTBEAT_MS;
			LOG_INF("hb t=%us link=%d ip=%s rssi=%d reconn=%u frames=%u "
				"8x=%d/%d led48=%d s8rc=%d touch=%d psram=%u ota=%d heap=%d",
				now_ms / 1000, link_state(),
				(link_ip() != NULL && link_ip()[0]) ? link_ip() : "-",
				(int)wifi_rssi(), (unsigned int)link_reconnects(), frames,
				led_engine_get_power() ? 1 : 0, led_engine_get_bright(),
				led_ctrl_is_on(), led_engine_last_rc(),
				(int)device_is_ready(DEVICE_DT_GET(DT_NODELABEL(cst816s))),
				(unsigned int)esp_psram_get_size(),
				ota_is_active() ? 1 : 0,
				system_heap_free());
			frames = 0;
		}

		k_sleep(K_MSEC(KEY_POLL_MS));
	}
}

K_THREAD_DEFINE(sup_tid, SUPERVISOR_STACK, supervisor_thread, NULL, NULL, NULL, 7, 0, 0);

/* ---------------- 入口 ---------------- */

int main(void)
{
	/* 0) PSRAM 自检：必须在任何 .ext_ram（LVGL 缓冲/堆）访问之前。
	 *    esp_psram 初始化失败是静默的（只 ets_printf 后 return）。 */
	if (!esp_psram_is_initialized()) {
		LOG_ERR("PSRAM init FAILED (check SPIRAM_MODE_OCT / board psram0 size)");
	} else {
		LOG_INF("PSRAM ready: %u bytes", (unsigned int)esp_psram_get_size());
	}

	__ASSERT(esp_psram_is_initialized(), "PSRAM init failed");

	LOG_INF("kharon_lcd + s3_wifi_portal booting (v%d)", OTA_LOCAL_VERSION);

	/* 1) 面板：初始化 + 白屏自检 */
	bool lcd_ok = device_is_ready(display_dev);

	if (!lcd_ok) {
		LOG_ERR("display device not ready (st7789v/mipi-dbi init failed)");
	} else {
		if (gpio_is_ready_dt(&bl_gpio)) {
			gpio_pin_configure_dt(&bl_gpio, GPIO_OUTPUT_ACTIVE);
			LOG_INF("backlight IO18 on");
		} else {
			LOG_WRN("backlight gpio not ready");
		}

		int rc = display_blanking_off(display_dev);

		LOG_INF("panel %d x %d, driver %s, blanking_off rc=%d",
			DT_PROP(DT_CHOSEN(zephyr_display), width),
			DT_PROP(DT_CHOSEN(zephyr_display), height), display_dev->name, rc);

		int frc = panel_fill(0xFFFF);

		LOG_INF("panel white fill rc=%d", frc);

		/*
		 * 已知硬件问题：本模组的背光不随 LCD_BL(IO18) 出光，把 IO18 直接接到
		 * 3V3 也不亮，已排除 GPIO/极性/走线。这里只按正常语义把背光脚拉到
		 * 有效电平，等模组硬件确认后再处理。
		 */
		if (gpio_is_ready_dt(&bl_gpio)) {
			gpio_pin_set_dt(&bl_gpio, 1);
		}
	}

	/* 2) IO8 八颗灯：状态已由 led_engine 的 SYS_INIT 初始化，线程首帧会应用 */

	touch_probe();

	/* 3) 呼吸时钟（IO48 的状态灯由 led_status 独占，它会用这个时钟） */
	led_clock_start();

	/*
	 * IO48 强制置亮（面板初始化之后）。
	 * 历史坑：早期版本的 overlay 把 IO45 也当 LCD_RST 用，led_status 的线程在 main
	 * 之前就起来、按"KEY 电平"轮询这个脚，面板初始化把 RST 拉高那一下被消抖判成
	 * "按了一下键" → led_ctrl 被 toggle 成 off → 整块灯写黑帧，现场表现是"IO48 根本不亮"。
	 * 现在 overlay 已不给面板 reset-gpios（复位走 SWRESET），IO45 是纯按键；
	 * 这里保留"初始化后置回 on"只是兜底，正常路径下灯色仍按 link_state 呼吸。
	 */
	led_ctrl_key_disable();
	led_ctrl_set(true);
	LOG_INF("IO48 status LED forced on (owner=led_status thread)");

	int st = breath_selftest();

	if (st != 0) {
		LOG_ERR("breath_sync selftest failed (%d)", st);
	} else {
		LOG_INF("breath_sync ok: lut 0x%08x, period %llu us",
			breath_lut_checksum(), BREATH_PERIOD_US);
	}

	/* 4) 建界面：先暂停 LVGL 的 timer handler，避免和渲染线程抢对象树 */
	if (lcd_ok) {
		lvgl_timer_handler_pause();
		ui_build();
		lvgl_timer_handler_resume();
		LOG_INF("LVGL ui built (LV_VERSION %d.%d.%d)", LVGL_VERSION_MAJOR,
			LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
	}

	/* 5) 网络栈事件分派 */
	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_SCAN_RESULT |
				     NET_EVENT_WIFI_SCAN_DONE |
				     NET_EVENT_WIFI_CONNECT_RESULT |
				     NET_EVENT_WIFI_DISCONNECT_RESULT |
				     NET_EVENT_WIFI_AP_ENABLE_RESULT |
				     NET_EVENT_WIFI_AP_STA_CONNECTED |
				     NET_EVENT_WIFI_AP_STA_DISCONNECTED);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, ipv4_event_handler, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	/* 6) Wi-Fi 的两个 net_if 是驱动初始化时才注册的（main 早于它跑），
	 *    必须等接口出现再开 AP，否则 ap_iface_get()/link_sta_iface() 都是 NULL。 */
	struct net_if *ap_if = NULL;
	struct net_if *sta_if = NULL;

	for (int i = 0; i < 50; i++) {
		ap_if = ap_iface_get();
		sta_if = link_sta_iface();
		if (ap_if != NULL && sta_if != NULL) {
			break;
		}
		k_msleep(100);
	}

	if (ap_if == NULL || sta_if == NULL) {
		LOG_ERR("APSTA interfaces not available after 5s (ap=%p sta=%p)",
			ap_if, sta_if);
		return 0;
	}

	LOG_INF("APSTA ifaces ready: ap=%p sta=%p", ap_if, sta_if);

	enable_softap();
	start_dns_hijack();

	int ret = http_server_start();

	if (ret) {
		LOG_ERR("HTTP server start failed (%d)", ret);
	}

	/* 7) NVS 凭据：settings_load() 会回调 cred_settings_set() */
	ret = settings_subsys_init();
	if (ret) {
		LOG_ERR("settings init failed (%d)", ret);
	} else {
		ret = settings_load();
		if (ret) {
			LOG_ERR("settings load failed (%d)", ret);
		}
	}

	/* 启动/崩溃计数必须排在 settings_load() 之后（靠 NVS 里的 dirty 标志判断异常退出） */
	ops_boot_init();
	cred_migrate_legacy();

	/* OTA 接收端：要从 settings 读回上次的 nonce，必须晚于 settings_load() */
	ota_srv_start();

	/* 公网 OTA 拉取端：l0 不认识 l2，真实函数在这里挂进去 */
	{
		static const struct cloud_ops_hooks cloud_hooks = {
			.ip = link_ip,
			.ssid = link_target_ssid,
			.rssi = wifi_rssi,
			.net_http = net_http_status,
			.net_dns_rc = net_dns_rc,
			.led_test = led_status_test,
		};

		cloud_ops_bind(&cloud_hooks);
	}

	ota_cloud_start();

	/* MQTT 与 OTA 共用同一把根 CA（OTA_CLOUD_SEC_TAG），必须排在它之后 */
	cloud_mqtt_start();

	/* 8) 有已保存网络就自动连（逐条轮，每条试满 AUTO_RETRY_MAX 次再换下一条） */
	link_boot_autoconnect();
	link_rssi_sampling_start();

	/* 音频采集已从构建中摘除：audio_stream.c 保留在源码目录，恢复时
	 * 重新登记 CMake 并在此处调用 audio_stream_start()。 */

	LOG_INF("kharon portal ready: AP=%s  url=http://%s.local/", AP_SSID,
		CONFIG_NET_HOSTNAME);

	/* 9) 上电自检挪到连接发起之后（它只验 AP 侧）：延后 10 s，不挡连接 */
	k_sleep(K_MSEC(10000));
	http_self_test("/api/wifi");

	return 0;
}

/*
 * led_status —— IO48 单颗状态灯的颜色计算（L2）
 *
 * 只负责“这一帧应该是什么颜色”，不再自己写 RMT、也不再开 25 fps 线程：
 * 渲染统一由 led_engine 的 20 ms 线程完成，避免 IO48 出现两个 writer。
 *
 * 颜色语义不变：
 *   红=未连接 / 蓝=连接中 / 绿=已连接 / 紫=OTA 进行中；
 *   云端 led_test 的临时覆盖在窗口内优先。
 */
#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "breath_sync.h"
#include "wifi_link.h"
#include "led_status.h"
#include "ota.h"

LOG_MODULE_REGISTER(portal_led, LOG_LEVEL_INF);

static struct breath_clock g_breath_clk;

/* 云端 led_test 的临时覆盖：到期自动失效，不改变正常状态色逻辑。 */
static volatile int32_t g_test_until_ms;
static uint8_t g_test_rgb[3];

int led_status_test(const char *color, int ms)
{
	uint8_t r = 0, g = 0, b = 0;

	if (color == NULL) {
		return -EINVAL;
	}
	if (strcmp(color, "red") == 0) {
		r = 160;
	} else if (strcmp(color, "green") == 0) {
		g = 160;
	} else if (strcmp(color, "blue") == 0) {
		b = 160;
	} else if (strcmp(color, "purple") == 0) {
		r = 150;
		b = 175;
	} else if (strcmp(color, "off") != 0) {
		return -EINVAL;
	}

	g_test_rgb[0] = r;
	g_test_rgb[1] = g;
	g_test_rgb[2] = b;
	g_test_until_ms = (int32_t)k_uptime_get_32() + (int32_t)(ms > 0 ? ms : 5000);
	LOG_INF("led test: %s for %d ms", color, ms > 0 ? ms : 5000);
	return 0;
}

void led_status_frame(uint8_t out[3])
{
	int64_t mono = (int64_t)k_uptime_get() * 1000;
	int64_t utc = breath_clock_now_us(&g_breath_clk, mono);
	uint64_t now_u = (utc > 0) ? (uint64_t)utc : 0ull;
	uint8_t lvl_grade = breath_clock_level(&g_breath_clk, mono);
	uint8_t gain = breath_gain_guard(100, lvl_grade);
	uint8_t base[3] = {0, 0, 0};
	uint8_t rendered[3] = {0, 0, 0};

	if ((int32_t)k_uptime_get_32() < g_test_until_ms) {
		base[0] = g_test_rgb[0];
		base[1] = g_test_rgb[1];
		base[2] = g_test_rgb[2];
	} else if (ota_is_active()) {
		base[0] = 150;   /* R */
		base[2] = 175;   /* B */
	} else {
		switch (link_state()) {
		case LINK_CONNECTED:
			base[1] = 160;
			base[0] = 4;
			break;
		case LINK_CONNECTING:
			base[2] = 160;
			break;
		default:
			base[0] = 160;
			break;
		}
	}

	breath_channels(now_u, base, 3, gain, rendered);
	out[0] = rendered[0];
	out[1] = rendered[1];
	out[2] = rendered[2];
}

void led_clock_start(void)
{
	breath_clock_init_freerun(&g_breath_clk, (int64_t)k_uptime_get() * 1000);
}

void led_clock_observe(int64_t mono_us, int64_t utc_us, int src, int32_t unc_us)
{
	breath_clock_observe_src(&g_breath_clk, mono_us, utc_us, (uint8_t)src, unc_us);
}

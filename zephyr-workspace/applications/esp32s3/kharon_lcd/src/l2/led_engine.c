/*
 * led_engine.c —— 8 颗 WS2812 效果引擎 + IO48 状态灯统一渲染（L2）
 *
 * 线程 20 ms 一帧（50 fps）。所有效果都从 k_uptime 重算，掉帧/重启不会累积漂移。
 * 状态用 mutex 保护；渲染线程先 copy 一份快照再算，绝不在持锁时做 RMT 传输。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "led_ctrl.h"
#include "led_engine.h"
#include "led_status.h"

LOG_MODULE_REGISTER(led_engine, LOG_LEVEL_INF);

#define FRAME_MS 20

static const struct device *const strip8 = DEVICE_DT_GET(DT_NODELABEL(led_strip8));

#if DT_HAS_ALIAS(led_strip)
static const struct device *const strip1 = DEVICE_DT_GET(DT_ALIAS(led_strip));
#define HAS_LED48 1
#else
#define HAS_LED48 0
#endif

struct px_state {
	bool on;
	uint8_t r;
	uint8_t g;
	uint8_t b;
	uint8_t level;      /* 0..100 */
};

struct engine_state {
	bool power;         /* IO8 总开关 */
	uint8_t bright;     /* IO8 总亮度 0..100 */
	uint8_t mode;
	uint16_t speed_ms;  /* 动效周期/步进 */
	uint8_t color[3];   /* 全局主色 */
	uint8_t color2[3];  /* 渐变副色 */
	struct px_state px[LED8_COUNT];
	uint8_t led48_mode; /* 0=auto 1=manual 2=off */
	bool led48_on;
	uint8_t led48_rgb[3];
	uint8_t led48_bright; /* 0..100 */
};

K_MUTEX_DEFINE(g_lock);
static struct engine_state g;
static atomic_t g_dirty = ATOMIC_INIT(1);
static atomic_t g_last_rc = ATOMIC_INIT(-999);

/* 灯状态持久化：颜色/亮度/模式存 NVS，重刷固件或重启后不会再回到七彩默认盘。 */
#define LED_STATE_MAGIC 0x4C454431u /* "LED1" */
#define LED_STATE_VER   1
struct led_state_blob {
	uint32_t magic;
	uint16_t ver;
	uint16_t rsv;
	struct engine_state st;
};

static void led_state_save(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(led_save_work, led_state_save);

static const char *const mode_names[LED_MODE_COUNT] = {
	"static", "rainbow", "breathe", "chase", "sparkle", "wave", "candle", "gradient", "off"
};

/* 默认就是原来 main.c 的 8 色盘：升级后首帧观感不变 */
static const uint8_t default_palette[LED8_COUNT][3] = {
	{0xFF, 0x00, 0x00}, {0xFF, 0x40, 0x00}, {0xFF, 0xFF, 0x00}, {0x00, 0xFF, 0x00},
	{0x00, 0xFF, 0xFF}, {0x00, 0x00, 0xFF}, {0x60, 0x00, 0xFF}, {0xFF, 0xFF, 0xFF},
};

static void state_defaults(void)
{
	memset(&g, 0, sizeof(g));
	g.power = true;
	g.bright = 100;
	g.mode = LED_MODE_STATIC;
	g.speed_ms = 1200;
	g.color[0] = 0xFF;
	g.color[1] = 0xFF;
	g.color[2] = 0xFF;
	g.color2[0] = 0x00;
	g.color2[1] = 0x80;
	g.color2[2] = 0xFF;
	for (int i = 0; i < LED8_COUNT; i++) {
		g.px[i].on = true;
		g.px[i].level = 100;
		g.px[i].r = default_palette[i][0];
		g.px[i].g = default_palette[i][1];
		g.px[i].b = default_palette[i][2];
	}
	g.led48_mode = 0; /* auto */
	g.led48_on = true;
	g.led48_rgb[2] = 0xFF;
	g.led48_bright = 100;
}

/* ---------------- 颜色工具 ---------------- */

static uint8_t scale8(uint8_t v, uint8_t f)
{
	return (uint8_t)(((uint16_t)v * f) / 255u);
}

/* h 0..255 六段色轮，s/v 0..255 */
static void hsv_to_rgb(uint8_t h, uint8_t s, uint8_t v, uint8_t out[3])
{
	uint8_t region = h / 43;
	uint8_t rem = (uint8_t)((h - region * 43) * 6);
	uint8_t p = (uint8_t)((v * (255 - s)) / 255);
	uint8_t q = (uint8_t)((v * (255 - ((s * rem) / 255))) / 255);
	uint8_t t = (uint8_t)((v * (255 - ((s * (255 - rem)) / 255))) / 255);

	switch (region) {
	case 0: out[0] = v; out[1] = t; out[2] = p; break;
	case 1: out[0] = q; out[1] = v; out[2] = p; break;
	case 2: out[0] = p; out[1] = v; out[2] = t; break;
	case 3: out[0] = p; out[1] = q; out[2] = v; break;
	case 4: out[0] = t; out[1] = p; out[2] = v; break;
	default: out[0] = v; out[1] = p; out[2] = q; break;
	}
}

/* 0..255 三角包络 */
static uint8_t tri(uint32_t t, uint32_t period)
{
	if (period < 2) {
		period = 2;
	}
	uint32_t p = (t % period) * 255u / period;

	return (uint8_t)(p < 128u ? p * 2u : (255u - p) * 2u);
}

/* ---------------- 效果渲染 ---------------- */

static void render_static(const struct engine_state *s, uint32_t now, struct led_rgb *out)
{
	for (int i = 0; i < LED8_COUNT; i++) {
		const struct px_state *p = &s->px[i];
		uint8_t f = (uint8_t)((uint16_t)p->level * s->bright / 100u * 255u / 100u);

		if (!s->power || !p->on || f == 0) {
			out[i] = (struct led_rgb){0};
		} else {
			out[i].r = scale8(p->r, f);
			out[i].g = scale8(p->g, f);
			out[i].b = scale8(p->b, f);
		}
	}
}

static void render_effect(const struct engine_state *s, uint32_t now, struct led_rgb *out)
{
	uint8_t base = (uint8_t)(s->bright * 255u / 100u);
	uint32_t speed = s->speed_ms ? s->speed_ms : 1200;
	uint8_t rgb[3];

	if (!s->power || s->bright == 0 || s->mode == LED_MODE_OFF) {
		for (int i = 0; i < LED8_COUNT; i++) {
			out[i] = (struct led_rgb){0};
		}
		return;
	}

	switch (s->mode) {
	case LED_MODE_RAINBOW:
		for (int i = 0; i < LED8_COUNT; i++) {
			uint8_t hue = (uint8_t)((now / (speed * 4u)) + (uint32_t)i * 32u);
			hsv_to_rgb(hue, 255, base, rgb);
			out[i] = (struct led_rgb){ .r = rgb[0], .g = rgb[1], .b = rgb[2] };
		}
		break;

	case LED_MODE_BREATHE: {
		uint8_t env = tri(now, speed * 2u);
		uint8_t f = scale8(base, env);

		for (int i = 0; i < LED8_COUNT; i++) {
			if (!s->px[i].on) {
				out[i] = (struct led_rgb){0};
				continue;
			}
			out[i] = (struct led_rgb){
				.r = scale8(s->color[0], f),
				.g = scale8(s->color[1], f),
				.b = scale8(s->color[2], f),
			};
		}
		break;
	}

	case LED_MODE_CHASE: {
		/* 用 1/16 像素的定点位置，灯珠之间按距离平滑衰减：
		 * 位置连续移动，不再一帧跳一整颗，尾巴 3 颗渐隐。 */
		/* 速度滑条是“一个完整周期的毫秒数”的一半节奏；
		 * 默认 1200 大约 300 ms 走一颗，既有速度又不抖。 */
		uint32_t step = speed / 4u > 60u ? speed / 4u : 60u;
		uint32_t period = step * LED8_COUNT;
		uint32_t head = (uint32_t)(((uint64_t)(now % period) * 16u) / step);
		uint32_t tail = 3u * 16u;

		for (int i = 0; i < LED8_COUNT; i++) {
			uint32_t pos = (uint32_t)i * 16u;
			uint32_t d = (head + LED8_COUNT * 16u - pos) % (LED8_COUNT * 16u);
			uint8_t env = 0;

			if (d < tail) {
				/* 平方衰减，头部最亮、尾部柔和收掉 */
				uint32_t k = tail - d; /* 1..48 */
				env = (uint8_t)((k * k * 255u) / (tail * tail));
			}

			out[i] = (struct led_rgb){
				.r = scale8(s->color[0], scale8(base, env)),
				.g = scale8(s->color[1], scale8(base, env)),
				.b = scale8(s->color[2], scale8(base, env)),
			};
		}
		break;
	}

	case LED_MODE_SPARKLE:
		for (int i = 0; i < LED8_COUNT; i++) {
			uint32_t rnd = sys_rand32_get();
			bool hit = (rnd % 1000u) < 110u;
			uint8_t f = hit ? 255 : 18;

			out[i] = (struct led_rgb){
				.r = scale8(hit ? 255 : s->color[0], scale8(base, f)),
				.g = scale8(hit ? 255 : s->color[1], scale8(base, f)),
				.b = scale8(hit ? 255 : s->color[2], scale8(base, f)),
			};
		}
		break;

	case LED_MODE_WAVE:
		for (int i = 0; i < LED8_COUNT; i++) {
			uint8_t env = tri(now / 3u + (uint32_t)i * 28u, 255);

			out[i] = (struct led_rgb){
				.r = scale8(s->color[0], scale8(base, env)),
				.g = scale8(s->color[1], scale8(base, env)),
				.b = scale8(s->color[2], scale8(base, env)),
			};
		}
		break;

	case LED_MODE_CANDLE:
		/* 两根不同周期的三角波叠加，模拟火苗低频晃动；
		 * 不再每帧取随机数，避免 20 ms 一次的硬跳变。 */
		for (int i = 0; i < LED8_COUNT; i++) {
			uint32_t t = now + (uint32_t)i * 211u;
			uint8_t a = tri(t, 1300);   /* 主晃动 */
			uint8_t b = tri(t / 3u, 1700); /* 副晃动，错开相位 */
			uint8_t flick = (uint8_t)(196u + (a * 42u) / 255u + (b * 17u) / 255u);
			uint8_t f = scale8(base, flick);

			out[i] = (struct led_rgb){
				.r = scale8(0xFF, f),
				.g = scale8(0x8A, f),
				.b = scale8(0x24, f),
			};
		}
		break;

	case LED_MODE_GRADIENT: {
		uint8_t shift = (uint8_t)(now / (speed * 4u));

		for (int i = 0; i < LED8_COUNT; i++) {
			uint8_t t = (uint8_t)((i * 255 / (LED8_COUNT - 1)) + shift);
			uint8_t inv = 255 - t;

			out[i] = (struct led_rgb){
				.r = scale8((uint8_t)(((uint16_t)s->color[0] * inv +
						     (uint16_t)s->color2[0] * t) / 255u), base),
				.g = scale8((uint8_t)(((uint16_t)s->color[1] * inv +
						     (uint16_t)s->color2[1] * t) / 255u), base),
				.b = scale8((uint8_t)(((uint16_t)s->color[2] * inv +
						     (uint16_t)s->color2[2] * t) / 255u), base),
			};
		}
		break;
	}

	default:
		render_static(s, now, out);
		break;
	}
}

/* ---------------- 渲染线程 ---------------- */

#define BOOT_SWEEP_MS 1300u
#define BOOT_TOTAL_MS 1800u

static uint32_t g_boot_start;

/* 上电特效：一道冷白光从 P1 扫到 P8，最后整串闪一下再落到持久化状态。
 * 只影响画面，不改任何保存的灯状态。 */
static void render_boot(uint32_t t, struct led_rgb *out)
{
	if (t < BOOT_SWEEP_MS) {
		uint32_t head = (t * 128u) / BOOT_SWEEP_MS;

		for (int i = 0; i < LED8_COUNT; i++) {
			uint32_t pos = (uint32_t)i * 16u;
			uint8_t env = 0;

			if (head >= pos) {
				uint32_t d = head - pos;

				if (d < 48u) {
					uint32_t k = 48u - d;

					env = (uint8_t)((k * k * 255u) / (48u * 48u));
				}
			}
			out[i] = (struct led_rgb){
				.r = scale8(0xB0, env),
				.g = scale8(0xEA, env),
				.b = scale8(0xFF, env),
			};
		}
		return;
	}

	uint32_t fade = BOOT_TOTAL_MS - t;
	uint8_t f = (uint8_t)(fade * 255u / (BOOT_TOTAL_MS - BOOT_SWEEP_MS));

	for (int i = 0; i < LED8_COUNT; i++) {
		out[i] = (struct led_rgb){ .r = f, .g = f, .b = f };
	}
}

static void render_once(void)
{
	struct engine_state s;
	struct led_rgb out[LED8_COUNT];
	uint32_t now = k_uptime_get_32();

	if (g_boot_start && now - g_boot_start < BOOT_TOTAL_MS) {
		bool power = led_engine_get_power();

		if (power) {
			render_boot(now - g_boot_start, out);
			int rc = led_strip_update_rgb(strip8, out, LED8_COUNT);

			atomic_set(&g_last_rc, rc);
			return;
		}
	}

	k_mutex_lock(&g_lock, K_FOREVER);
	memcpy(&s, &g, sizeof(s));
	k_mutex_unlock(&g_lock);

	if (s.mode == LED_MODE_STATIC || s.mode == LED_MODE_OFF) {
		render_static(&s, now, out);
	} else {
		render_effect(&s, now, out);

		/* 动效模式也要尊重逐颗的亮灭/亮度，否则网页里关掉某颗，
		 * 下一帧又被 rainbow/chase 等效果点亮。 */
		for (int i = 0; i < LED8_COUNT; i++) {
			if (!s.px[i].on || s.px[i].level == 0) {
				out[i] = (struct led_rgb){0};
			} else if (s.px[i].level < 100) {
				out[i].r = scale8(out[i].r, (uint8_t)(s.px[i].level * 255u / 100u));
				out[i].g = scale8(out[i].g, (uint8_t)(s.px[i].level * 255u / 100u));
				out[i].b = scale8(out[i].b, (uint8_t)(s.px[i].level * 255u / 100u));
			}
		}
	}

	int rc = led_strip_update_rgb(strip8, out, LED8_COUNT);

	atomic_set(&g_last_rc, rc);
	if (rc != 0 && (now % 1000u) < FRAME_MS) {
		LOG_WRN("strip8 update failed (%d)", rc);
	}

#if HAS_LED48
	struct led_rgb px = {0};

	if (led_ctrl_is_on() && s.led48_mode != 2) {
		if (s.led48_mode == 1) {
			uint8_t f = (uint8_t)(s.led48_bright * 255u / 100u);

			if (s.led48_on) {
				px.r = scale8(s.led48_rgb[0], f);
				px.g = scale8(s.led48_rgb[1], f);
				px.b = scale8(s.led48_rgb[2], f);
			}
		} else {
			uint8_t rgb[3] = {0};

			led_status_frame(rgb);
			px.r = rgb[0];
			px.g = rgb[1];
			px.b = rgb[2];
		}
	}

	if (device_is_ready(strip1)) {
		(void)led_strip_update_rgb(strip1, &px, 1);
	}
#endif
}

static void engine_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_msleep(1000); /* 等 RMT/pulse_io 设备就绪，避免开机第一帧报 -ENODEV */
	g_boot_start = k_uptime_get_32();

	while (true) {
		render_once();

		/* 静态画面不需要 50 fps 重发；有 dirty 或动效时按帧率跑。 */
		if (atomic_get(&g_dirty)) {
			atomic_set(&g_dirty, 0);
			/* 1.5 s 内没有新改动才落盘，避免拖亮度滑条时写爆 NVS */
			(void)k_work_reschedule(&led_save_work, K_MSEC(1500));
		} else {
			k_mutex_lock(&g_lock, K_FOREVER);
			bool animated = g.mode != LED_MODE_STATIC && g.mode != LED_MODE_OFF;
			k_mutex_unlock(&g_lock);

			if (!animated) {
				k_msleep(FRAME_MS * 5);
				continue;
			}
		}
		k_msleep(FRAME_MS);
	}
}

K_THREAD_DEFINE(led_engine_tid, 4096, engine_thread, NULL, NULL, NULL, 2, 0, 0);

/* ---------------- 对外 setter ---------------- */

void led_engine_set_power(bool on)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	g.power = on;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

bool led_engine_get_power(void)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	bool v = g.power;
	k_mutex_unlock(&g_lock);
	return v;
}

void led_engine_set_bright(int pct)
{
	if (pct < 0) {
		pct = 0;
	}
	if (pct > 100) {
		pct = 100;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	g.bright = (uint8_t)pct;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

int led_engine_get_bright(void)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	int v = g.bright;
	k_mutex_unlock(&g_lock);
	return v;
}

int led_engine_set_mode(const char *name)
{
	if (name == NULL) {
		return -EINVAL;
	}
	/* “关闭”不再是一个可选模式：关灯走总开关/全关按钮，
	 * 避免用户换色时把模式状态带到 off 出不来。 */
	if (strcmp(name, "off") == 0) {
		return -EINVAL;
	}
	for (int i = 0; i < LED_MODE_COUNT; i++) {
		if (strcmp(name, mode_names[i]) == 0) {
			k_mutex_lock(&g_lock, K_FOREVER);
			g.mode = (uint8_t)i;
			k_mutex_unlock(&g_lock);
			atomic_set(&g_dirty, 1);
			return 0;
		}
	}
	return -EINVAL;
}

const char *led_engine_mode_name(void)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	int m = g.mode;
	k_mutex_unlock(&g_lock);
	return (m >= 0 && m < LED_MODE_COUNT) ? mode_names[m] : "static";
}

void led_engine_set_speed(int ms)
{
	if (ms < 20) {
		ms = 20;
	}
	if (ms > 5000) {
		ms = 5000;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	g.speed_ms = (uint16_t)ms;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

int led_engine_get_speed(void)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	int v = g.speed_ms;
	k_mutex_unlock(&g_lock);
	return v;
}

int led_engine_last_rc(void)
{
	return (int)atomic_get(&g_last_rc);
}

void led_engine_set_all_color(uint8_t r, uint8_t gg, uint8_t b)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	g.color[0] = r;
	g.color[1] = gg;
	g.color[2] = b;
	/* 颜色是当前模式的参数，不是模式本身：色轮换色不能把彩虹/呼吸/渐变
	 * 打回静态。模式只由 led_engine_set_mode() / 预设显式改变。 */
	for (int i = 0; i < LED8_COUNT; i++) {
		g.px[i].on = true;
		g.px[i].r = r;
		g.px[i].g = gg;
		g.px[i].b = b;
	}
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

void led_engine_set_all_level(int pct)
{
	if (pct < 0) {
		pct = 0;
	}
	if (pct > 100) {
		pct = 100;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	for (int i = 0; i < LED8_COUNT; i++) {
		g.px[i].level = (uint8_t)pct;
		g.px[i].on = pct > 0;
	}
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

void led_engine_set_all_on(bool on)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	g.power = on;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

/* ---------------- 场景预设 ---------------- */

static void scene_apply(uint8_t mode, uint8_t bright, uint16_t speed,
			const uint8_t c1[3], const uint8_t c2[3], bool all_on)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	g.mode = mode;
	g.bright = bright;
	g.speed_ms = speed;
	memcpy(g.color, c1, 3);
	memcpy(g.color2, c2, 3);
	if (all_on) {
		for (int i = 0; i < LED8_COUNT; i++) {
			g.px[i].on = true;
			g.px[i].level = 100;
			g.px[i].r = c1[0];
			g.px[i].g = c1[1];
			g.px[i].b = c1[2];
		}
	}
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
}

int led_engine_set_preset(const char *name)
{
	if (name == NULL) {
		return -EINVAL;
	}

	static const uint8_t warm[3] = {0xFF, 0xB0, 0x5C};
	static const uint8_t sunset_a[3] = {0xFF, 0x5E, 0x2C};
	static const uint8_t sunset_b[3] = {0x78, 0x00, 0x5A};
	static const uint8_t ocean_a[3] = {0x00, 0x5A, 0xFF};
	static const uint8_t ocean_b[3] = {0x00, 0xDC, 0xC8};
	static const uint8_t forest[3] = {0x28, 0xB4, 0x5A};
	static const uint8_t party[3] = {0xFF, 0xFF, 0xFF};
	static const uint8_t reading[3] = {0xFF, 0xE0, 0xBE};
	static const uint8_t night[3] = {0xFF, 0x5A, 0x14};
	static const uint8_t off[3] = {0, 0, 0};

	if (strcmp(name, "warm") == 0) {
		scene_apply(LED_MODE_STATIC, 60, 1200, warm, warm, true);
	} else if (strcmp(name, "sunset") == 0) {
		scene_apply(LED_MODE_GRADIENT, 55, 2000, sunset_a, sunset_b, true);
	} else if (strcmp(name, "ocean") == 0) {
		scene_apply(LED_MODE_GRADIENT, 55, 1800, ocean_a, ocean_b, true);
	} else if (strcmp(name, "forest") == 0) {
		scene_apply(LED_MODE_STATIC, 50, 1200, forest, forest, true);
	} else if (strcmp(name, "party") == 0) {
		scene_apply(LED_MODE_RAINBOW, 80, 800, party, party, true);
	} else if (strcmp(name, "reading") == 0) {
		scene_apply(LED_MODE_STATIC, 80, 1200, reading, reading, true);
	} else if (strcmp(name, "night") == 0) {
		scene_apply(LED_MODE_STATIC, 12, 1200, night, night, true);
	} else if (strcmp(name, "off") == 0) {
		scene_apply(LED_MODE_OFF, 100, 1200, off, off, true);
	} else {
		return -EINVAL;
	}
	return 0;
}

int led_engine_set_pixel(int idx, uint8_t r, uint8_t gg, uint8_t b, int level)
{
	if (idx < 0 || idx >= LED8_COUNT) {
		return -EINVAL;
	}
	if (level < 0) {
		level = 0;
	}
	if (level > 100) {
		level = 100;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	/* 只有真正点亮/改色才切到静态；单纯把某颗关掉不应打断正在跑的动效 */
	if (level > 0) {
		g.mode = LED_MODE_STATIC;
	}
	g.px[idx].r = r;
	g.px[idx].g = gg;
	g.px[idx].b = b;
	g.px[idx].level = (uint8_t)level;
	g.px[idx].on = level > 0;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
	return 0;
}

int led_engine_set_pixel_on(int idx, bool on)
{
	if (idx < 0 || idx >= LED8_COUNT) {
		return -EINVAL;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	g.px[idx].on = on;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
	return 0;
}

int led_engine_set_pixel_level(int idx, int level)
{	if (idx < 0 || idx >= LED8_COUNT) {
		return -EINVAL;
	}
	if (level < 0) {
		level = 0;
	}
	if (level > 100) {
		level = 100;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	g.px[idx].level = (uint8_t)level;
	g.px[idx].on = level > 0;
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
	return 0;
}

void led_engine_get_pixel(int idx, uint8_t *r, uint8_t *gr, uint8_t *gb, int *level, bool *on)
{
	if (idx < 0 || idx >= LED8_COUNT) {
		return;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	if (r) {
		*r = g.px[idx].r;
	}
	if (gr) {
		*gr = g.px[idx].g;
	}
	if (gb) {
		*gb = g.px[idx].b;
	}
	if (level) {
		*level = g.px[idx].level;
	}
	if (on) {
		*on = g.px[idx].on;
	}
	k_mutex_unlock(&g_lock);
}

void led_engine_set_led48_auto(void)
{
	k_mutex_lock(&g_lock, K_FOREVER);
	g.led48_mode = 0;
	k_mutex_unlock(&g_lock);
	led_ctrl_set(true);
	atomic_set(&g_dirty, 1);
}

void led_engine_set_led48(bool on, uint8_t r, uint8_t gg, uint8_t b, int bright)
{
	if (bright < 0) {
		bright = 0;
	}
	if (bright > 100) {
		bright = 100;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	g.led48_mode = on ? 1 : 2;
	g.led48_on = on;
	g.led48_rgb[0] = r;
	g.led48_rgb[1] = gg;
	g.led48_rgb[2] = b;
	g.led48_bright = (uint8_t)bright;
	k_mutex_unlock(&g_lock);
	led_ctrl_set(on);
	atomic_set(&g_dirty, 1);
}

void led_engine_led48_test(const char *color, int ms)
{
	(void)led_status_test(color, ms);
	atomic_set(&g_dirty, 1);
}

/* ---------------- JSON 解析 ---------------- */

static const char *find_key(const char *json, const char *key)
{
	char pat[32];

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *p = strstr(json, pat);

	if (p == NULL) {
		return NULL;
	}
	p += strlen(pat);
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p != ':') {
		return NULL;
	}
	p++;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	return p;
}

static bool jint(const char *json, const char *key, int *out)
{
	const char *p = find_key(json, key);

	if (p == NULL) {
		return false;
	}
	*out = (int)strtol(p, NULL, 0);
	return true;
}

static bool jbool(const char *json, const char *key, bool *out)
{
	const char *p = find_key(json, key);

	if (p == NULL) {
		return false;
	}
	if (strncmp(p, "true", 4) == 0 || *p == '1') {
		*out = true;
	} else {
		*out = false;
	}
	return true;
}

static bool jstr(const char *json, const char *key, char *out, size_t len)
{
	const char *p = find_key(json, key);

	if (p == NULL || *p != '"') {
		return false;
	}
	p++;
	size_t i = 0;

	while (*p && *p != '"' && i + 1 < len) {
		out[i++] = *p++;
	}
	out[i] = '\0';
	return true;
}

/* 支持 "#RRGGBB" / "RRGGBB" */
static bool jhex(const char *json, const char *key, uint8_t rgb[3])
{
	char hex[8];

	if (!jstr(json, key, hex, sizeof(hex))) {
		return false;
	}
	const char *p = hex;

	if (*p == '#') {
		p++;
	}
	if (strlen(p) != 6) {
		return false;
	}
	char part[3] = {0};

	for (int i = 0; i < 3; i++) {
		part[0] = p[i * 2];
		part[1] = p[i * 2 + 1];
		rgb[i] = (uint8_t)strtoul(part, NULL, 16);
	}
	return true;
}

int led_engine_apply_json(const char *json)
{
	if (json == NULL) {
		return -EINVAL;
	}

	int hits = 0;
	int v = 0;
	bool b = false;
	char s[16];
	uint8_t rgb[3];

	if (jstr(json, "preset", s, sizeof(s))) {
		if (led_engine_set_preset(s) == 0) {
			hits++;
		}
	}
	if (jstr(json, "mode", s, sizeof(s))) {
		if (led_engine_set_mode(s) == 0) {
			hits++;
		}
	}
	if (jint(json, "speed", &v)) {
		led_engine_set_speed(v);
		hits++;
	}
	if (jbool(json, "power", &b)) {
		led_engine_set_power(b);
		hits++;
	}
	if (jint(json, "bright", &v) && find_key(json, "pixel") == NULL) {
		led_engine_set_bright(v);
		hits++;
	}

	/* IO48 */
	if (jstr(json, "led48", s, sizeof(s))) {
		if (strcmp(s, "auto") == 0) {
			led_engine_set_led48_auto();
		} else if (strcmp(s, "off") == 0) {
			led_engine_set_led48(false, 0, 0, 0, 0);
		} else if (strcmp(s, "on") == 0) {
			int r = 255, g = 255, bb = 255, br = 100;

			(void)jint(json, "r48", &r);
			(void)jint(json, "g48", &g);
			(void)jint(json, "b48", &bb);
			(void)jint(json, "bright48", &br);
			led_engine_set_led48(true, (uint8_t)r, (uint8_t)g, (uint8_t)bb, br);
		}
		hits++;
	}

	int idx = -1;

	if (jint(json, "pixel", &idx)) {
		if (idx >= 0 && idx < LED8_COUNT) {
			int r = 255, g = 255, bb = 255, lvl = 100;

			/* 网页 query 用 pr/pg/pb/plevel/pon，MQTT 控制台沿用同一套 key；
			 * 同时兼容 r/g/b/level/on 的简写。 */
			if (!jint(json, "r", &r)) {
				(void)jint(json, "pr", &r);
			}
			if (!jint(json, "g", &g)) {
				(void)jint(json, "pg", &g);
			}
			if (!jint(json, "b", &bb)) {
				(void)jint(json, "pb", &bb);
			}
			if (!jint(json, "level", &lvl)) {
				(void)jint(json, "plevel", &lvl);
			}

			bool off = false;

			if (jbool(json, "on", &b) && !b) {
				off = true;
			}
			if (jbool(json, "pon", &b) && !b) {
				off = true;
			}
			if (off) {
				lvl = 0;
			}
			(void)led_engine_set_pixel(idx, (uint8_t)r, (uint8_t)g, (uint8_t)bb, lvl);
			hits++;
		}
	} else {
		if (jhex(json, "hex", rgb) || jhex(json, "color", rgb)) {
			led_engine_set_all_color(rgb[0], rgb[1], rgb[2]);
			hits++;
		} else {
			int r = 0, g = 0, bb = 0;
			bool any = false;

			any |= jint(json, "r", &r);
			any |= jint(json, "g", &g);
			any |= jint(json, "b", &bb);
			if (any) {
				led_engine_set_all_color((uint8_t)r, (uint8_t)g, (uint8_t)bb);
				hits++;
			}
		}
		if (jint(json, "level", &v)) {
			led_engine_set_all_level(v);
			hits++;
		}
		if (jbool(json, "on", &b)) {
			led_engine_set_all_on(b);
			hits++;
		}
	}

	return hits ? 0 : -ENOENT;
}

/* ---------------- 状态快照 ---------------- */

size_t led_engine_state_json(char *out, size_t len)
{
	struct engine_state s;

	if (out == NULL || len < 32) {
		return 0;
	}
	k_mutex_lock(&g_lock, K_FOREVER);
	memcpy(&s, &g, sizeof(s));
	k_mutex_unlock(&g_lock);

	size_t n = 0;
	int rc;

	rc = snprintf(out + n, len - n,
		      "{\"power\":%s,\"bright\":%u,\"mode\":\"%s\",\"speed\":%u,"
		      "\"color\":[%u,%u,%u],\"color2\":[%u,%u,%u],\"pixels\":[",
		      s.power ? "true" : "false", s.bright, mode_names[s.mode],
		      s.speed_ms, s.color[0], s.color[1], s.color[2],
		      s.color2[0], s.color2[1], s.color2[2]);
	if (rc < 0) {
		return 0;
	}
	n += (size_t)rc;
	if (n >= len) {
		out[len - 1] = '\0';
		return len - 1;
	}

	for (int i = 0; i < LED8_COUNT; i++) {
		if (n >= len - 1) {
			break;
		}
		rc = snprintf(out + n, len - n,
			      "%s{\"on\":%s,\"r\":%u,\"g\":%u,\"b\":%u,\"level\":%u}",
			      i ? "," : "", s.px[i].on ? "true" : "false",
			      s.px[i].r, s.px[i].g, s.px[i].b, s.px[i].level);
		if (rc < 0) {
			break;
		}
		n += (size_t)rc;
	}
	if (n >= len) {
		out[len - 1] = '\0';
		return len - 1;
	}

	rc = snprintf(out + n, len - n,
		      "],\"led48\":{\"mode\":\"%s\",\"on\":%s,\"bright\":%u,"
		      "\"r\":%u,\"g\":%u,\"b\":%u},\"rc\":%d}",
		      s.led48_mode == 0 ? "auto" : (s.led48_mode == 1 ? "manual" : "off"),
		      s.led48_on ? "true" : "false", s.led48_bright,
		      s.led48_rgb[0], s.led48_rgb[1], s.led48_rgb[2],
		      (int)atomic_get(&g_last_rc));
	if (rc > 0) {
		n += (size_t)rc;
	}
	if (n >= len) {
		n = len - 1;
	}
	out[n] = '\0';
	return n;
}

/* settings_load() 回调：把上次落盘的灯状态读回来 */
static int led_state_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (strcmp(name, "state") != 0) {
		return -ENOENT;
	}

	struct led_state_blob b;

	if (len < sizeof(b) || read_cb(cb_arg, &b, sizeof(b)) < 0) {
		return -EINVAL;
	}
	if (b.magic != LED_STATE_MAGIC || b.ver != LED_STATE_VER) {
		return 0;
	}

	/* 简单范围校验，坏数据就退回默认盘 */
	if (b.st.bright > 100 || b.st.mode >= LED_MODE_COUNT ||
	    b.st.speed_ms < 20 || b.st.speed_ms > 5000 ||
	    b.st.led48_mode > 2 || b.st.led48_bright > 100) {
		LOG_WRN("led state invalid, keep defaults");
		return 0;
	}
	for (int i = 0; i < LED8_COUNT; i++) {
		if (b.st.px[i].level > 100) {
			LOG_WRN("led px%d level invalid, keep defaults", i);
			return 0;
		}
	}

	k_mutex_lock(&g_lock, K_FOREVER);
	g = b.st;
	/* 旧状态里可能还存着“关闭”模式；新模式列表不再提供它，
	 * 迁移回静态，避免网页下拉出现空值。 */
	if (g.mode == LED_MODE_OFF) {
		g.mode = LED_MODE_STATIC;
	}
	k_mutex_unlock(&g_lock);
	atomic_set(&g_dirty, 1);
	LOG_INF("led state restored: mode=%s bright=%u", mode_names[g.mode], g.bright);
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(led_state, "led", NULL, led_state_set, NULL, NULL);

/* 延迟落盘：把当前状态整块写进 NVS */
static void led_state_save(struct k_work *work)
{
	ARG_UNUSED(work);
	struct led_state_blob b = {
		.magic = LED_STATE_MAGIC,
		.ver = LED_STATE_VER,
		.rsv = 0,
	};

	k_mutex_lock(&g_lock, K_FOREVER);
	b.st = g;
	k_mutex_unlock(&g_lock);

	int rc = settings_save_one("led/state", &b, sizeof(b));

	if (rc != 0) {
		LOG_WRN("save led state failed (%d)", rc);
	}
}

/* 首次上电把默认状态推进去；K_THREAD_DEFINE 的线程在 main 之前跑，
 * 这里用 SYS_INIT 保证 g 在第一次 render 之前已初始化。 */
static int led_engine_init(void)
{
	state_defaults();
	return 0;
}

SYS_INIT(led_engine_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);


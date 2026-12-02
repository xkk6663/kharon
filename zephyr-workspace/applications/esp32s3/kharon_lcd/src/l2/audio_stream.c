/*
 * audio_stream.c —— INMP441 麦克风 → I2S0 RX → 16 kHz/16-bit mono PCM
 *
 * 接线（INMP441）：
 *   1 L/R -> GND（固定左声道）
 *   2 WS  -> IO4
 *   3 SCK -> IO5
 *   4 SD  -> IO6
 *   5 VDD -> 3V3
 *   6 GND -> GND
 *
 * INMP441 输出 24-bit I2S，L/R 接地时数据在左槽。这里按 32-bit stereo 槽接收，
 * 取左槽高 16 位（24-bit 左对齐 → 丢掉最低 8 位），再一级去直流。
 * 右槽是 0，不参与。
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "audio_stream.h"
#include "cloud_mqtt.h"
#include "psram_mem.h"

LOG_MODULE_REGISTER(audio_stream, LOG_LEVEL_INF);

#define I2S_NODE DT_NODELABEL(i2s0)

#define AUDIO_RING_BYTES (128 * 1024)     /* 约 4 秒 @ 16 kHz/16-bit */
#define AUDIO_I2S_BLOCK 1024              /* 128 帧 × 2 槽 × 4 B */
#define AUDIO_PCM_CHUNK 1024              /* TCP/MQTT 每包 1 KB，约 32 ms */
#define AUDIO_I2S_SLAB_BLOCKS 3
#define AUDIO_THREAD_STACK 4096

/* 二分诊断开关全部关闭，进入正式音频路径。 */
#define AUDIO_DIAG_NO_START 0
#define AUDIO_DIAG_NO_I2S 0
#define AUDIO_DIAG_I2S_START_ONLY 0
/* 第四级：只读 I2S block 并立刻归还，不转换、不写 ring、不发送。 */
#define AUDIO_DIAG_READ_ONLY 0

K_MEM_SLAB_DEFINE(g_i2s_slab, AUDIO_I2S_BLOCK, AUDIO_I2S_SLAB_BLOCKS, 4);
K_MUTEX_DEFINE(g_ring_lock);
/* capture / tx 线程都可能被系统中断打断；Xtensa 中断跑在当前线程栈上，
 * 所以两个音频线程栈都留在内部 RAM。PSRAM 只放大缓冲（ring、队列、JSON）。 */
static uint8_t g_cap_stack[AUDIO_THREAD_STACK]
	__aligned(ARCH_STACK_PTR_ALIGN);
static uint8_t g_tx_stack[AUDIO_THREAD_STACK]
	__aligned(ARCH_STACK_PTR_ALIGN);

static struct k_thread g_cap_thread;
static struct k_thread g_tx_thread;
static const struct device *const g_i2s = DEVICE_DT_GET(I2S_NODE);

/* 只有 ring 放 PSRAM；I2S DMA 的 slab、线程栈、队列都在内部 RAM。
 * OTA 写 Flash 时 PSRAM 可能不可访问，所以门闩只保护 ring。 */
static uint8_t g_ring[AUDIO_RING_BYTES] KHARON_PSRAM_BSS;
static uint8_t g_tx_chunk[AUDIO_PCM_CHUNK] KHARON_PSRAM_BSS;
static uint32_t g_head;
static uint32_t g_tail;
static uint32_t g_used;
static uint32_t g_ring_drops;
static atomic_t g_ota_blocked = ATOMIC_INIT(0);
static atomic_t g_started = ATOMIC_INIT(0);
static atomic_t g_peak = ATOMIC_INIT(0);
static atomic_t g_raw_l = ATOMIC_INIT(0);
static atomic_t g_raw_r = ATOMIC_INIT(0);
static bool g_i2s_running;
static int32_t g_dc;
static uint32_t g_blocks;
static uint32_t g_bytes;

static int ring_write(const int16_t *pcm, size_t len)
{
	if (len == 0) {
		return 0;
	}

	int rc = 0;

	k_mutex_lock(&g_ring_lock, K_FOREVER);

	/* 门闩为真时绝不能碰 PSRAM；OTA 线程会在写 Flash 前先拿同一把锁。 */
	if (atomic_get(&g_ota_blocked)) {
		k_mutex_unlock(&g_ring_lock);
		return -EAGAIN;
	}

	if (len > AUDIO_RING_BYTES) {
		len = AUDIO_RING_BYTES;
	}

	if (g_used + len > AUDIO_RING_BYTES) {
		uint32_t drop = g_used + len - AUDIO_RING_BYTES;

		g_tail = (g_tail + drop) % AUDIO_RING_BYTES;
		g_used -= drop;
		g_ring_drops += drop;
		rc = -ENOSPC;
	}

	size_t left = len;
	const uint8_t *src = (const uint8_t *)pcm;
	size_t off = g_head;

	while (left > 0) {
		size_t n = MIN(left, AUDIO_RING_BYTES - off);

		memcpy(&g_ring[off], src, n);
		src += n;
		left -= n;
		off = (off + n) % AUDIO_RING_BYTES;
	}

	g_head = (g_head + len) % AUDIO_RING_BYTES;
	g_used += len;
	k_mutex_unlock(&g_ring_lock);

	return rc;
}

static size_t ring_read(uint8_t *dst, size_t len)
{
	size_t n = 0;

	k_mutex_lock(&g_ring_lock, K_FOREVER);
	if (atomic_get(&g_ota_blocked) || g_used < AUDIO_PCM_CHUNK) {
		k_mutex_unlock(&g_ring_lock);
		return 0;
	}

	n = MIN(g_used, len);
	size_t left = n;
	uint8_t *out = dst;
	size_t off = g_tail;

	while (left > 0) {
		size_t part = MIN(left, AUDIO_RING_BYTES - off);

		memcpy(out, &g_ring[off], part);
		out += part;
		left -= part;
		off = (off + part) % AUDIO_RING_BYTES;
	}

	g_tail = (g_tail + n) % AUDIO_RING_BYTES;
	g_used -= n;
	k_mutex_unlock(&g_ring_lock);
	return n;
}

static void ring_flush(void)
{
	k_mutex_lock(&g_ring_lock, K_FOREVER);
	g_head = 0;
	g_tail = 0;
	g_used = 0;
	g_ring_drops = 0;
	k_mutex_unlock(&g_ring_lock);
}

static int i2s_start(void)
{
	if (g_i2s_running) {
		return 0;
	}

	struct i2s_config cfg = {
		.word_size = 32,
		.channels = 2,	/* I2S 格式下驱动固定 2 槽/帧；右槽为 0 */
		.format = I2S_FMT_DATA_FORMAT_I2S,
		.options = I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER,
		.frame_clk_freq = AUDIO_STREAM_RATE,
		.mem_slab = &g_i2s_slab,
		.block_size = AUDIO_I2S_BLOCK,
		.timeout = 100,
	};

	int rc = i2s_configure(g_i2s, I2S_DIR_RX, &cfg);

	if (rc != 0) {
		LOG_ERR("i2s_configure failed (%d)", rc);
		return rc;
	}

	rc = i2s_trigger(g_i2s, I2S_DIR_RX, I2S_TRIGGER_START);
	if (rc != 0) {
		LOG_ERR("i2s START failed (%d)", rc);
		return rc;
	}

	g_i2s_running = true;
	LOG_INF("I2S RX started: %d Hz, 32-bit stereo slots, INMP441 left",
		AUDIO_STREAM_RATE);
	return 0;
}

static void i2s_stop(void)
{
	if (!g_i2s_running) {
		return;
	}

	int rc = i2s_trigger(g_i2s, I2S_DIR_RX, I2S_TRIGGER_DROP);

	LOG_DBG("I2S RX stopped (%d)", rc);
	g_i2s_running = false;
}

static size_t convert_block(const void *block, size_t bytes, int16_t *pcm)
{
	const uint32_t *src = (const uint32_t *)block;
	size_t frames = MIN(bytes / 8, (size_t)(AUDIO_I2S_BLOCK / 8));
	int32_t peak = 0;
	int32_t raw_l = 0;
	int32_t raw_r = 0;

	for (size_t i = 0; i < frames; i++) {
		/* 左槽高 16 位；INMP441 24-bit 数据左对齐在 32-bit 槽里。 */
		int32_t s = (int32_t)(src[2 * i] >> 16);

		/* 原始 24-bit 峰值只用于判断麦克风到底有没有数据。 */
		int32_t l24 = (int32_t)(src[2 * i] & 0x00FFFFFF);
		int32_t r24 = (int32_t)(src[2 * i + 1] & 0x00FFFFFF);

		if (l24 & 0x00800000) {
			l24 |= 0xFF000000;
		}
		if (r24 & 0x00800000) {
			r24 |= 0xFF000000;
		}
		if (l24 < 0) {
			l24 = -l24;
		}
		if (r24 < 0) {
			r24 = -r24;
		}
		if (l24 > raw_l) {
			raw_l = l24;
		}
		if (r24 > raw_r) {
			raw_r = r24;
		}

		/* 一阶高通去 DC，时间常数约 512 个样点（≈31 Hz）。 */
		g_dc += (s - g_dc) >> 9;
		int32_t y = s - g_dc;

		if (y > 32767) {
			y = 32767;
		} else if (y < -32768) {
			y = -32768;
		}
		pcm[i] = (int16_t)y;
		int32_t a = y < 0 ? -y : y;

		if (a > peak) {
			peak = a;
		}
	}

	atomic_set(&g_peak, peak);
	atomic_set(&g_raw_l, raw_l);
	atomic_set(&g_raw_r, raw_r);
	return frames * sizeof(int16_t);
}

static void audio_capture_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	uint32_t last_log = k_uptime_get_32();

	while (true) {
		if (!atomic_get(&g_started)) {
			k_sleep(K_MSEC(100));
			continue;
		}

#if AUDIO_DIAG_NO_I2S
		k_sleep(K_MSEC(1000));
		continue;
#endif

		if (atomic_get(&g_ota_blocked)) {
			i2s_stop();
			k_sleep(K_MSEC(50));
			continue;
		}

		if (i2s_start() != 0) {
			k_sleep(K_MSEC(500));
			continue;
		}

#if AUDIO_DIAG_I2S_START_ONLY
		while (true) {
			k_sleep(K_MSEC(1000));
		}
#endif

		void *block = NULL;
		size_t size = 0;
		int rc = i2s_read(g_i2s, &block, &size);

		if (rc != 0) {
			if (rc != -EAGAIN) {
				LOG_WRN("i2s read failed (%d), restart", rc);
				i2s_stop();
				k_sleep(K_MSEC(200));
			}
			continue;
		}

		if (atomic_get(&g_ota_blocked)) {
			k_mem_slab_free(&g_i2s_slab, block);
			continue;
		}

#if AUDIO_DIAG_READ_ONLY
		k_mem_slab_free(&g_i2s_slab, block);
		continue;
#endif

		int16_t pcm[AUDIO_I2S_BLOCK / 8];
		size_t n = convert_block(block, size, pcm);

		k_mem_slab_free(&g_i2s_slab, block);

		if (n > 0) {
			(void)ring_write(pcm, n);
			g_blocks++;
			g_bytes += n;
		}

		uint32_t now = k_uptime_get_32();

		if (now - last_log >= 5000) {
			last_log = now;

			uint32_t used, drops;

			k_mutex_lock(&g_ring_lock, K_FOREVER);
			used = g_used;
			drops = g_ring_drops;
			k_mutex_unlock(&g_ring_lock);

			LOG_INF("audio: blocks=%u bytes=%u peak=%d ring=%u drops=%u",
				g_blocks, g_bytes, (int)atomic_get(&g_peak),
				used, drops);
		}
	}
}

static void audio_tx_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	uint8_t *chunk = g_tx_chunk;

	while (true) {
		if (atomic_get(&g_ota_blocked) || !atomic_get(&g_started)) {
			k_sleep(K_MSEC(100));
			continue;
		}

		/* 采集块 8 ms 一个；10 ms 轮询能把 4 块攒成 1 KB 再发，
		 * 比每块单独发少 3/4 的 MQTT/TLS 包头。 */
		k_sleep(K_MSEC(10));

		size_t n = ring_read(chunk, AUDIO_PCM_CHUNK);

		if (n > 0) {
			(void)cloud_mqtt_publish_audio(chunk, n);
		}
	}
}

int audio_stream_start(void)
{
#if AUDIO_DIAG_NO_START
	LOG_WRN("audio start disabled for boot isolation");
	return -ENODEV;
#endif
	if (atomic_get(&g_started)) {
		return 0;
	}

	if (!device_is_ready(g_i2s)) {
		LOG_ERR("i2s0 not ready (check overlay/pinctrl)");
		return -ENODEV;
	}

	atomic_set(&g_started, 1);
	cloud_mqtt_audio_init();
	k_thread_create(&g_cap_thread, (k_thread_stack_t *)g_cap_stack,
			AUDIO_THREAD_STACK, audio_capture_thread, NULL, NULL, NULL,
			10, 0, K_NO_WAIT);
	k_thread_name_set(&g_cap_thread, "audio_cap");
	k_thread_create(&g_tx_thread, (k_thread_stack_t *)g_tx_stack,
			AUDIO_THREAD_STACK, audio_tx_thread, NULL, NULL, NULL,
			11, 0, K_NO_WAIT);
	k_thread_name_set(&g_tx_thread, "audio_tx");

	LOG_INF("audio stream ready: %d Hz/16-bit/mono, ring %d KB in PSRAM",
		AUDIO_STREAM_RATE, AUDIO_RING_BYTES / 1024);
	return 0;
}

void audio_stream_ota_gate(bool active)
{
	/* 先拿 ring 锁，等正在进行的 PSRAM memcpy 结束，再置门闩。 */
	k_mutex_lock(&g_ring_lock, K_FOREVER);
	atomic_set(&g_ota_blocked, active ? 1 : 0);
	k_mutex_unlock(&g_ring_lock);

	if (active) {
		/* 写 Flash 前的旧音频不能在 OTA 结束后“补播”。 */
		ring_flush();
		cloud_mqtt_audio_flush();
		LOG_WRN("audio paused for OTA flash window");
	} else {
		LOG_INF("audio resumed after OTA");
	}
}

bool audio_stream_active(void)
{
	return atomic_get(&g_started) != 0;
}

void audio_stream_status_json(char *out, size_t len)
{
	uint32_t used, drops;

	k_mutex_lock(&g_ring_lock, K_FOREVER);
	used = g_used;
	drops = g_ring_drops;
	k_mutex_unlock(&g_ring_lock);

	snprintf(out, len,
		 "\"audio\":{\"active\":%s,\"rate\":%d,\"bits\":16,\"channels\":1,"
		 "\"ring\":%u,\"ring_cap\":%u,\"drops\":%u,\"blocks\":%u,\"bytes\":%u,"
		 "\"peak\":%d,\"rl\":%d,\"rr\":%d}",
		 audio_stream_active() ? "true" : "false", AUDIO_STREAM_RATE,
		 used, AUDIO_RING_BYTES, drops, g_blocks, g_bytes,
		 (int)atomic_get(&g_peak), (int)atomic_get(&g_raw_l),
		 (int)atomic_get(&g_raw_r));
}

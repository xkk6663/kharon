/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * f411_dac_adc —— 把视频里的 DAC→ADC 回环实验搬到 STM32F411CE（Black Pill）。
 *
 * ★ 硬件事实：STM32F411 没有 DAC。
 *   ST 数据手册只列 1 个 12-bit ADC；Zephyr 的 stm32f411.dtsi 也没有 dac1 节点。
 *   因此这里用 TIM4_CH1(PB6) 的硬件 PWM + RC 低通做“等效 DAC”，
 *   再用 ADC1_IN1(PA1) 采回来。实验目标不变：
 *     设定 0/1/2/3 V → 等稳定 → ADC 读数 → 打印设定值、实测值、误差。
 *
 * 接线（详见教程）：
 *   PB6 ── 1 kΩ ──┬── PA1 (ADC1_IN1)
 *                 │
 *                10 µF
 *                 │
 *                GND
 *
 * 为什么不是 100 nF：PWM 是 20 kHz 方波，1 kΩ + 100 nF 的纹波约 0.8 V；
 * 1 kΩ + 10 µF 把纹波压到 ~10 mV，ADC 才能读出稳定的直流电平。
 *
 * ★ 没有 RC 也能跑：PB6-PA1 直连时 ADC 读到 0/Vref 两档方波，固件自动
 *   改用“高电平占比 × Vref”还原占空比电压（src=direct）；接了 RC 则按
 *   直流均值读（src=rc）。两种接线同一份固件，无需改代码。
 *
 * 串口：USART1 PA9/PA10 → DAP-Link CDC，115200 8N1。
 * 输出：每秒一行，包含 48 个采样点的 ASCII 波形（1 Hz 采样，窗口 48 s）。
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/sys/printk.h>
#include <zephyr/version.h>

#define PWM_CHANNEL 1
#define PWM_FREQ_HZ 20000U
#define PWM_PERIOD_NS (1000000000U / PWM_FREQ_HZ)

#define ADC_CHANNEL 1
#define ADC_RESOLUTION 12
#define ADC_FULL_SCALE ((1 << ADC_RESOLUTION) - 1)

#define ADC_SAMPLE_INTERVAL_US 513U
#define REPORT_PERIOD_MS 1000
#define STEP_PERIOD_MS 2000
#define WAVE_N 48

static const struct device *pwm = DEVICE_DT_GET(DT_NODELABEL(pwm4));
static const struct device *adc = DEVICE_DT_GET(DT_NODELABEL(adc1));

static uint16_t adc_sample;
static struct adc_sequence adc_seq = {
	/* Zephyr 4.x：单通道用 bitmask，不再是 channel_id。 */
	.channels = BIT(ADC_CHANNEL),
	.resolution = ADC_RESOLUTION,
	.buffer = &adc_sample,
	.buffer_size = sizeof(adc_sample),
};

/*
 * 1 s 统计窗。直连 PB6-PA1 时 ADC 看到的是 20 kHz 方波（0 / Vref 两档），
 * 数高电平占比即可还原占空比；接了 1k+10uF RC 后是稳定直流，直接取均值。
 * 两种接线都不用改代码，按采样跨度自动选。
 */
static uint32_t acc_sum;
static uint32_t acc_high;
static uint32_t acc_n;
static uint16_t acc_min;
static uint16_t acc_max;

static uint16_t wave[WAVE_N];
static int wave_len;
static uint16_t vref_mv = 3300U;

/* 8 级灰度：0 V 是空格，3.3 V 是 # */
static const char levels[] = " .:-=+*#";

static int pwm_set_mv(uint16_t mv)
{
	uint64_t pulse_ns;

	if (mv >= vref_mv) {
		pulse_ns = PWM_PERIOD_NS;
	} else {
		pulse_ns = (uint64_t)mv * PWM_PERIOD_NS / vref_mv;
	}
	return pwm_set(pwm, PWM_CHANNEL, PWM_PERIOD_NS, pulse_ns,
		       PWM_POLARITY_NORMAL);
}

static void acc_reset(void)
{
	acc_sum = 0;
	acc_high = 0;
	acc_n = 0;
	acc_min = ADC_FULL_SCALE;
	acc_max = 0;
}

static int adc_accumulate(void)
{
	int ret;

	ret = adc_read(adc, &adc_seq);
	if (ret < 0) {
		return ret;
	}
	acc_sum += adc_sample;
	acc_n++;
	if (adc_sample > (ADC_FULL_SCALE / 2U)) {
		acc_high++;
	}
	if (adc_sample < acc_min) {
		acc_min = adc_sample;
	}
	if (adc_sample > acc_max) {
		acc_max = adc_sample;
	}
	return 0;
}

/**
 * 返回本统计窗的等效电压。
 * span 大 = 直连方波，用高电平占比；span 小 = RC 后的直流，用均值。
 */
static uint16_t acc_result_mv(uint16_t *span_mv, const char **mode)
{
	uint16_t span;

	if (acc_n == 0U) {
		*span_mv = 0;
		*mode = "none";
		return 0;
	}
	span = (uint16_t)(acc_max - acc_min);
	*span_mv = span;
	if (span > (ADC_FULL_SCALE / 8U)) {
		*mode = "direct";
		/* 高电平占比 × Vref：分子是 high，分母只除样本数，不能再除满量程。 */
		return (uint16_t)(((uint64_t)acc_high * vref_mv) / acc_n);
	}
	*mode = "rc";
	return (uint16_t)(((uint64_t)acc_sum * vref_mv)
			  / ((uint64_t)acc_n * ADC_FULL_SCALE));
}

static void wave_push(uint16_t mv)
{
	if (wave_len < WAVE_N) {
		wave[wave_len++] = mv;
		return;
	}
	for (int i = 1; i < WAVE_N; i++) {
		wave[i - 1] = wave[i];
	}
	wave[WAVE_N - 1] = mv;
}

static void wave_print(uint16_t mv)
{
	char line[WAVE_N + 1];
	uint16_t level;

	for (int i = 0; i < wave_len; i++) {
		level = (uint16_t)(((uint32_t)wave[i] * 7U) / vref_mv);
		if (level > 7U) {
			level = 7U;
		}
		line[i] = levels[level];
	}
	line[wave_len] = '\0';

	/* 末尾再放一个当前位置标记，便于确认“这一行是刚采到的”。 */
	printk("wave adc=%4umV  |%s| %s\n", mv, line,
	       mv >= 3300U ? "!" : "");
}

int main(void)
{
	static const uint16_t setpoints_mv[] = {0, 1000, 2000, 3000};
	uint32_t step = 0;
	uint16_t mv = 0;
	uint16_t target_mv;
	int64_t next_step_ms;
	int64_t next_report_ms;
	int ret;

	printk("\n=== f411_dac_adc (PWM -> ADC, RC optional) ===\n");
	printk("board   : %s\n", CONFIG_BOARD_TARGET);
	printk("kernel  : %s\n", KERNEL_VERSION_STRING);
	printk("reason  : STM32F411 has NO DAC; PB6 PWM -> PA1 ADC\n");
	printk("pwm     : pwm4 ch%u PB6, %u Hz; ADC: adc1 ch%u PA1, %u-bit\n",
	       PWM_CHANNEL, PWM_FREQ_HZ, ADC_CHANNEL, ADC_RESOLUTION);
	printk("wiring  : direct PB6-PA1 OK; optional RC: 1k + 10uF to GND\n");
	printk("wave    : %d points @ 1 Hz; ADC %u us/sample\n",
	       WAVE_N, ADC_SAMPLE_INTERVAL_US);

	if (!device_is_ready(pwm) || !device_is_ready(adc)) {
		printk("device not ready: pwm=%d adc=%d\n",
		       device_is_ready(pwm), device_is_ready(adc));
		return -1;
	}

	vref_mv = adc_ref_internal(adc);
	if (vref_mv == 0U || vref_mv > 5000U) {
		vref_mv = 3300U;
	}
	printk("adc vref: %u mV\n", vref_mv);

	{
		struct adc_channel_cfg cfg = {
			.gain = ADC_GAIN_1,
			.reference = ADC_REF_INTERNAL,
			.acquisition_time = ADC_ACQ_TIME_DEFAULT,
			.channel_id = ADC_CHANNEL,
		};

		ret = adc_channel_setup(adc, &cfg);
		if (ret < 0) {
			printk("adc_channel_setup failed: %d\n", ret);
			return ret;
		}
	}

	ret = pwm_set_mv(setpoints_mv[0]);
	if (ret < 0) {
		printk("pwm_set failed: %d\n", ret);
		return ret;
	}

	printk("start: 0V -> 1V -> 2V -> 3V, 2s each; PASS if |err| <= 50 mV\n");
	printk("adc window: %u us/sample, 1 s report; direct wire auto-detected\n",
	       ADC_SAMPLE_INTERVAL_US);

	acc_reset();
	next_step_ms = k_uptime_get() + STEP_PERIOD_MS;
	next_report_ms = k_uptime_get() + REPORT_PERIOD_MS;

	while (true) {
		int64_t now = k_uptime_get();

		/* 先结算上一窗，再切档：避免切档瞬间把两档混进同一窗。 */
		if (now >= next_report_ms) {
			uint16_t span_mv;
			const char *mode;
			int err;
			int aerr;

			mv = acc_result_mv(&span_mv, &mode);
			err = (int)mv - (int)setpoints_mv[step];
			aerr = err < 0 ? -err : err;
			printk("wave t=%3llds set=%4umV adc=%4umV err=%4dmV span=%4umV hi=%lu/%lu src=%s %s\n",
			       k_uptime_get() / 1000, setpoints_mv[step], mv, err,
			       span_mv, (unsigned long)acc_high, (unsigned long)acc_n,
			       mode, aerr <= 50 ? "PASS" : "FAIL");
			/* 上面这行是“数值证据”；下一行是同一窗口的 ASCII 波形。 */
			wave_push(mv);
			wave_print(mv);
			acc_reset();
			next_report_ms += REPORT_PERIOD_MS;
		}

		if (now >= next_step_ms) {
			step = (step + 1U) % ARRAY_SIZE(setpoints_mv);
			target_mv = setpoints_mv[step];
			ret = pwm_set_mv(target_mv);
			if (ret < 0) {
				printk("pwm_set %umV failed: %d\n", target_mv, ret);
			}
			acc_reset();
			next_step_ms += STEP_PERIOD_MS;
		}

		ret = adc_accumulate();
		if (ret < 0) {
			printk("adc_read failed: %d\n", ret);
		}

		/*
		 * 513 us = 10.26 个 20 kHz PWM 周期（相位每点前进 0.26 周期 = 13 us）。
		 * 510 us 正好是 10.2 周期，5 个点就回到同一相位，会把 30.3% 占空比
		 * 读成 40%；513 us 的 13/50 步进在 50 个点内遍历全部相位。
		 */
		k_busy_wait(ADC_SAMPLE_INTERVAL_US);
	}

	return 0;
}

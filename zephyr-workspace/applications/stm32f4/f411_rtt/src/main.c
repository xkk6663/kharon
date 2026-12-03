/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * f411_rtt —— RTT 上的"控制台 + 命令通道"，用来对照别的项目那套手写实现：
 *
 *   那边（components/rtt）                    这边（Zephyr）
 *   --------------------------------------    -----------------------------------
 *   手改三份 .ld，RAM 尾部切 4K 给控制块      CONFIG_SEGGER_RTT_SECTION_CUSTOM
 *   main() 第一句 ElabRtt_Init()              SYS_INIT(PRE_KERNEL_1) 自动调用
 *   手写行缓冲 + ElabRtt_Poll 轮询            uart_rtt 驱动 + shell 自己的线程
 *   手写 info/stat/led 解析                   SHELL_CMD_REGISTER
 *   RdOff 回写放在循环之后再执行回调          ？（这个坑在这套结构里不存在）
 *
 * 所以这份 main.c 里**没有**任何"读控制块、搬指针、切行"的代码。
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/version.h>
#include <zephyr/retention/bootmode.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbd_msg.h>
#include <zephyr/sys/iterable_sections.h>

#include <SEGGER_RTT.h>

LOG_MODULE_REGISTER(f411_rtt, CONFIG_LOG_DEFAULT_LEVEL);

/* 控制块本体：section 由 CONFIG_SEGGER_RTT_SECTION_CUSTOM 放在 RAM 起始，
 * 符号名与 SEGGER 原版一致（主机侧扫内存/查符号都认这个名字）。 */
extern SEGGER_RTT_CB _SEGGER_RTT;

#define HB_PERIOD_MS 1000

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static atomic_t hb_total = ATOMIC_INIT(0);

/* ------------------------------------------------------------------ 心跳 */
/* 心跳走 LOG_INF → up[1]，与控制台/shell 的 up[0] 分开：
 * 这样 shell 回包不会被日志插进半行（"撕裂行"正是报告 §L2 要避免的）。 */
static void hb_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	uint32_t n = 0;

	while (1) {
		k_sleep(K_MSEC(HB_PERIOD_MS));
		n++;
		atomic_set(&hb_total, n);
		LOG_INF("[hb] tick=%u up0_free=%u up1_free=%u",
			n, SEGGER_RTT_GetAvailWriteSpace(0),
			SEGGER_RTT_GetAvailWriteSpace(1));
	}
}

K_THREAD_DEFINE(hb_tid, 1024, hb_thread, NULL, NULL, NULL, 5, 0, 0);

/* --------------------------------------------------------------- 呼吸灯 */
/* 从 f411_breath 搬过来的那一段。为什么还是"软件 PWM"：
 * F411 的 PC13 只复用给 RTC/TAMP，没有 TIMx_CHy 通道，硬件 PWM 到不了这颗灯。
 * 1 kHz 帧 + k_busy_wait 切占空比，亮度分辨率 1 µs（≈0.1%）。
 *
 * 和 f411_breath 的差别只有一处：这边的 PWM 跑在独立线程（优先级 6，低于
 * shell/hb 的 5），所以 shell 命令和日志可以抢占忙等的帧 —— 代价是偶尔
 * 一帧被拉长（统计里的 late），这也是为什么"带 RTT 之后 PWM 还正不正"
 * 要靠下面的 frame avg/min/max 来判，而不是靠眼睛。 */
#define PWM_PERIOD_US 1000
#define BREATH_PRIORITY 6

/* sin^2 曲线，0→1000→0 一个完整周期，单位 µs（占空比 = duty / 1000） */
static const uint16_t duty_lut[] = {
	0, 2, 10, 22, 38, 59, 84, 113, 146, 183, 222, 264, 309, 355, 402, 451,
	500, 549, 598, 645, 691, 736, 778, 817, 854, 887, 916, 941, 962, 978, 990, 998,
	1000, 998, 990, 978, 962, 941, 916, 887, 854, 817, 778, 736, 691, 645, 598, 549,
	500, 451, 402, 355, 309, 264, 222, 183, 146, 113, 84, 59, 38, 22, 10, 2, 0
};

/* 每一档保持 47 帧 → 65 × 47 ≈ 3055 帧 ≈ 3.05 s 一次完整呼吸 */
#define FRAMES_PER_STEP 47

static atomic_t breath_on = ATOMIC_INIT(1);
static volatile uint16_t breath_duty;   /* 当前占空比（µs），给 stat 命令看 */

static void breath_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	uint32_t step = 0, frame_in_step = 0;
	uint32_t period_sum = 0, period_n = 0, period_max = 0, period_min = UINT32_MAX;
	uint32_t late = 0;
	int64_t last_report = k_uptime_get();

	while (1) {
		if (!atomic_get(&breath_on)) {
			gpio_pin_set_dt(&led, 0);
			breath_duty = 0;
			step = 0;
			frame_in_step = 0;
			k_msleep(20);          /* 关灯时把 CPU 让出去，别空转 */
			continue;
		}

		uint32_t t0 = k_cycle_get_32();
		uint16_t on_us = duty_lut[step];

		breath_duty = on_us;
		if (on_us > 0) {
			gpio_pin_set_dt(&led, 1);
			k_busy_wait(on_us);
		}
		gpio_pin_set_dt(&led, 0);
		k_busy_wait(PWM_PERIOD_US - on_us);

		/* 帧长统计：只用"两次采样之差"，k_cycle_get_32 回绕相减照样正确 */
		uint32_t dur = (uint32_t)((uint64_t)(k_cycle_get_32() - t0) * 1000000ULL /
					  sys_clock_hw_cycles_per_sec());
		if (dur > PWM_PERIOD_US + 50) {
			late++;             /* 被 shell/日志抢占拉长的帧 */
		}
		period_sum += dur;
		period_n++;
		if (dur < period_min) {
			period_min = dur;
		}
		if (dur > period_max) {
			period_max = dur;
		}

		if (++frame_in_step >= FRAMES_PER_STEP) {
			frame_in_step = 0;
			step = (step + 1) % ARRAY_SIZE(duty_lut);
		}

		/* 每 2 s 报一次：占空比 + 帧长，写在 up[1]（和 [hb] 一条通道） */
		if (k_uptime_get() - last_report >= 2000) {
			LOG_INF("[breath] duty=%4u us frame avg=%u min=%u max=%u late=%u",
				duty_lut[step], period_sum / period_n,
				period_min == UINT32_MAX ? 0 : period_min,
				period_max, late);
			last_report = k_uptime_get();
			period_sum = 0;
			period_n = 0;
			period_min = UINT32_MAX;
			period_max = 0;
			late = 0;
		}
	}
}

K_THREAD_DEFINE(breath_tid, 1024, breath_thread, NULL, NULL, NULL, BREATH_PRIORITY, 0, 0);

/* ------------------------------------------------------------- shell 命令 */
static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "board  : %s", CONFIG_BOARD_TARGET);
	shell_print(sh, "kernel : %s", KERNEL_VERSION_STRING);
	shell_print(sh, "rtt cb : 0x%08X  %d up / %d down",
		    (unsigned int)(uintptr_t)&_SEGGER_RTT,
		    (int)_SEGGER_RTT.MaxNumUpBuffers,
		    (int)_SEGGER_RTT.MaxNumDownBuffers);

	for (int i = 0; i < _SEGGER_RTT.MaxNumUpBuffers; i++) {
		shell_print(sh, "  up[%d]   %-10s %5u B",
			    i,
			    _SEGGER_RTT.aUp[i].sName ? _SEGGER_RTT.aUp[i].sName : "-",
			    (unsigned int)_SEGGER_RTT.aUp[i].SizeOfBuffer);
	}
	for (int i = 0; i < _SEGGER_RTT.MaxNumDownBuffers; i++) {
		shell_print(sh, "  down[%d] %-10s %5u B",
			    i,
			    _SEGGER_RTT.aDown[i].sName ? _SEGGER_RTT.aDown[i].sName : "-",
			    (unsigned int)_SEGGER_RTT.aDown[i].SizeOfBuffer);
	}
	return 0;
}

static int cmd_stat(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "uptime : %lld ms", k_uptime_get());
	shell_print(sh, "hb     : %ld", (long)atomic_get(&hb_total));
	shell_print(sh, "breath : %s  duty=%u us", atomic_get(&breath_on) ? "ON" : "OFF",
		    (unsigned int)breath_duty);
	shell_print(sh, "up[0]  : free %u B", SEGGER_RTT_GetAvailWriteSpace(0));
	shell_print(sh, "up[1]  : free %u B", SEGGER_RTT_GetAvailWriteSpace(1));
	shell_print(sh, "down[0]: pending %u B", SEGGER_RTT_HasData(0));
	return 0;
}

static int cmd_led(const struct shell *sh, size_t argc, char **argv)
{
	if (argc != 2) {
		shell_error(sh, "用法: led breath|on|off");
		return -EINVAL;
	}
	if (!strcmp(argv[1], "breath")) {
		atomic_set(&breath_on, 1);
		shell_print(sh, "led breath: ON");
	} else if (!strcmp(argv[1], "on")) {
		atomic_set(&breath_on, 0);      /* 先停呼吸，再由人接管电平 */
		gpio_pin_set_dt(&led, 1);
		shell_print(sh, "led on（呼吸已停）");
	} else if (!strcmp(argv[1], "off")) {
		atomic_set(&breath_on, 0);
		gpio_pin_set_dt(&led, 0);
		shell_print(sh, "led off（呼吸已停）");
	} else {
		shell_error(sh, "只认 breath / on / off");
		return -EINVAL;
	}
	return 0;
}

static int cmd_reset(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "reboot...");
	/* 关键：先把回包写出去再复位 —— 与报告 C38o"先提交读指针再执行回调"同一原则。
	 * shell 这边不需要手动搬 RdOff，因为消费由 uart_rtt 驱动/后端负责。 */
	k_msleep(20);
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

static int cmd_dfu(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	/* 软入口：把 boot mode 写进 retained RAM，再复位。
	 * 复位后由 MCUboot 的 io_detect_boot_mode()（boot/zephyr/io.c:199）读同一地址，
	 * 命中就清标志、进 serial recovery —— 等价 nRF 的 "DFU 按钮 / 1200-bps touch"，
	 * 但不需要拔插 USB、也不需要按住 KEY。
	 *
	 * 顺序不能反：先写标志再复位。写失败就不要复位，否则会"看起来什么都没发生"
	 * 却又丢了当前运行态，排查时很难往这上面想。 */
	int rc = bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);

	if (rc != 0) {
		shell_error(sh, "bootmode_set 失败 (%d)：检查 DT 里的 zephyr,boot-mode / RETENTION_BOOT_MODE", rc);
		return rc;
	}

	shell_print(sh, "dfu: boot mode -> bootloader，200 ms 后复位（新口 2fe3:0004）");
	/* 给 USB CDC 一点时间把这一行发出去：立刻复位的话主机只会看到端口消失 */
	k_msleep(200);
	sys_reboot(SYS_REBOOT_COLD);

	return 0;
}

SHELL_CMD_ARG_REGISTER(info, NULL, "打印板子/RTT 控制块/通道布局", cmd_info, 1, 0);
SHELL_CMD_ARG_REGISTER(stat, NULL, "运行时计数与各通道余量", cmd_stat, 1, 0);
SHELL_CMD_ARG_REGISTER(led, NULL, "led breath|on|off", cmd_led, 2, 0);
SHELL_CMD_ARG_REGISTER(reset, NULL, "软复位", cmd_reset, 1, 0);
SHELL_CMD_ARG_REGISTER(dfu, NULL, "复位进 MCUboot serial recovery（USB 2fe3:0004）", cmd_dfu, 1, 0);

/* ------------------------------------------------------- 1200 bps touch */
/* nRF 的第三个入口：主机把 CDC 口设成 1200 bps、然后关掉端口（一个字节都不写），
 * bootloader 就把这个"敲門"当成"请进 DFU"。nRF5 SDK 的 nrfutil 就是这么干的。
 *
 * Zephyr 的 usbd_cdc_acm 没有内置这条，但**不需要改 zephyr 树**：
 *   usbd_cdc_acm.c:592 收到 SET_LINE_CODING 后会把 dwDTERate 存进 data->uart_cfg，
 *   并 usbd_msg_pub_device(..., USBD_MSG_CDC_ACM_LINE_CODING)。
 * 所以这里注册一条 msg 回调，再用 uart_config_get() 把 baud 读回来
 * （需要 CONFIG_UART_USE_RUNTIME_CONFIGURE=y 才会编出 .config_get）。
 *
 * 为什么不在回调里直接复位：回调跑在 usbd 线程、且控制传输可能还没回 ACK；
 * 先 schedule 100 ms，让主机那边的 close() 正常走完，再"写标志 + 复位"。
 * 写标志失败就**不要**复位 —— 否则看起来像"什么都没发生"，见 cmd_dfu 的同款注释。 */
#if defined(CONFIG_UART_USE_RUNTIME_CONFIGURE)
static const struct device *const cdc_uart = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart0));

static void touch_reboot_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	sys_reboot(SYS_REBOOT_COLD);
}
static K_WORK_DELAYABLE_DEFINE(touch_reboot, touch_reboot_handler);

static void usb_msg_handler(struct usbd_context *const ctx, const struct usbd_msg *const msg)
{
	ARG_UNUSED(ctx);

	if (msg->type != USBD_MSG_CDC_ACM_LINE_CODING) {
		return;
	}

	struct uart_config cfg;

	if (uart_config_get(cdc_uart, &cfg) != 0) {
		return;
	}

	if (cfg.baudrate != 1200U) {
		return;
	}

	LOG_INF("1200 bps touch：进 recovery（baud=%u）", cfg.baudrate);

	if (bootmode_set(BOOT_MODE_TYPE_BOOTLOADER) != 0) {
		LOG_ERR("1200 bps touch: bootmode_set 失败，不复位");
		return;
	}

	k_work_schedule(&touch_reboot, K_MSEC(100));
}

/* 注册时机：usbd_msg_register_cb() 在设备 already enabled 时会返回 -EBUSY
 * （usbd_msg.c:97），而 cdc_acm_serial 是在 APPLICATION 级（默认 90）SYS_INIT 里
 * 使能的。所以用 POST_KERNEL(60)：内核已起来（mutex 可用），又早于 90。 */
static int usb_touch_init(void)
{
	int n = 0;

	STRUCT_SECTION_FOREACH(usbd_context, itr) {
		if (usbd_msg_register_cb(itr, usb_msg_handler) == 0) {
			n++;
		}
	}

	if (n == 0) {
		LOG_ERR("1200 bps touch: 没有可注册的 usbd context（msg 回调未生效）");
	}

	return 0;
}
SYS_INIT(usb_touch_init, POST_KERNEL, 60);
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

/* ------------------------------------------------------------------- 启动 */
/* OTA 的唯一判据：这行横幅。升级前后文案不同，一眼能看出跑的是哪个镜像。
 * 版本号由 CMakeLists 的 project(... VERSION ...) + 本目录 VERSION 文件
 * 一起决定（mcumgr list 报的也是它），横幅里的版本只是给人看的。
 * 括号里写当前升级模式：单槽 overwrite / 双槽 swap —— 换模式时顺手改这句，
 * 免得"镜像换了但横幅没换"，把验收看串。 */
#ifndef FW_VERSION
#define FW_VERSION "0.0.0"
#endif
#define FW_TAG "v" FW_VERSION " (单槽 overwrite)"

int main(void)
{
	printk("\n=== f411_rtt ready: " FW_TAG " ===\n");

	if (!gpio_is_ready_dt(&led)) {
		LOG_ERR("led0 not ready");
		return -1;
	}
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	LOG_INF("boot: board=%s kernel=%s cb=0x%08X",
		CONFIG_BOARD_TARGET, KERNEL_VERSION_STRING,
		(unsigned int)(uintptr_t)&_SEGGER_RTT);
	LOG_INF("led0=%s pin %u, soft PWM %u us frame（PC13 没有 TIMx 通道）",
		led.port->name, led.pin, PWM_PERIOD_US);
	return 0;
}


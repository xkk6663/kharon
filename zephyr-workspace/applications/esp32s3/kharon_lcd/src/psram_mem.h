/*
 * psram_mem.h —— 只给“纯 CPU 访问、不参与 Flash 写、不参与 DMA”的数据用。
 *
 * .ext_ram.bss     由 esp_psram.c 在 PSRAM 初始化后整体清零；
 * .ext_ram_noinit  不清零，适合线程栈（和原来的 .noinit 语义一致）。
 *
 * 注意：
 *  - 不要把 OTA/云下载线程栈放进来。写内部 Flash 时 PSRAM 可能短暂不可访问，
 *    栈在 PSRAM 上会在 cache 关闭窗口里直接崩。
 *  - 不要把 Wi-Fi 静态收发缓冲、LCD DMA 缓冲放进来，除非已经实测过对应路径。
 */
#ifndef KHARON_PSRAM_MEM_H
#define KHARON_PSRAM_MEM_H

#define KHARON_PSRAM_BSS __attribute__((section(".ext_ram.bss")))

/* 给 Zephyr 线程栈用：段名必须匹配 *(.ext_ram_noinit.*)。
 * 等价于 K_THREAD_STACK_DEFINE()，只是把 .noinit 换成 PSRAM 的 noinit 段。 */
#define KHARON_PSRAM_STACK(sym, size) \
	struct z_thread_stack_element sym[K_THREAD_STACK_LEN(size)] \
		__aligned(ARCH_THREAD_STACK_OBJ_ALIGN(size)) \
		__attribute__((section(".ext_ram_noinit.app")))

#endif /* KHARON_PSRAM_MEM_H */

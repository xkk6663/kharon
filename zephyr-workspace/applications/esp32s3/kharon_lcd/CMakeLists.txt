cmake_minimum_required(VERSION 3.20.0)
set(KCONFIG_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(kharon_lcd)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# 三层结构（L2 服务 → L1 接口 → L0 平台，main 只编排顺序）。
# 源清单逐个列名而不是 GLOB：新增文件必须显式登记。
target_sources(app PRIVATE
	src/main.c
	# ---- L0 平台后端：OTA / 运行记账 / 云命令
	src/l0/cloud_ops.c
	src/l0/ops.c
	src/l0/ota.c
	src/l0/ota_cloud.c
	# ---- L1 接口层：HTTP 公共底座 / Wi-Fi API / 页面 / 开发者入口
	src/l1/api_dev.c
	src/l1/api_led.c
	src/l1/api_wifi.c
	src/l1/http_core.c
	src/l1/page.c
	src/l1/selftest.c
	src/l1/shell_cmds.c
	# ---- L2 服务层：凭据 / 扫描 / 链路 / SoftAP / DNS 劫持 / 出网自检 / 对时 / 灯
	src/l2/cred.c
	# audio_stream.c 暂时从构建摘除（麦克风调试暂停，保留源码便于恢复）
	src/l2/cloud_mqtt.c
	src/l2/cloud_rpc.c
	src/l2/dns_hijack.c
	src/l2/led_ctrl.c
	src/l2/led_engine.c
	src/l2/led_status.c
	src/l2/netcheck.c
	src/l2/portal_ap.c
	src/l2/time_sync.c
	src/l2/wifi_link.c
	src/l2/wifi_scan.c
)

# include 顺序 = 层间依赖顺序，不要打乱：同名头以先出现的目录为准。
# breath_sync / ota_engine 由 elab-app-common module 提供（zephyr_include_directories 全局可见）。
target_include_directories(app PRIVATE
	${APP_SRC}/l1
	${APP_SRC}/l2
	${APP_SRC}/l0
	${APP_SRC}
)

# HTTP server 的资源是按服务名分组的 iterable section，段名动态拼出，
# 必须在应用侧显式声明，否则链接期报 undefined reference。
zephyr_linker_sources(SECTIONS ${CMAKE_CURRENT_SOURCE_DIR}/sections-rom.ld)

# LVGL 的 static 堆（.lvgl_heap，32 KB）不需要我们再动手：ESP32-S3 生成的
# linker.cmd 里 `.ext_ram` 已经把 *(.lvgl_heap*) 收进去，实测（g2/g3 map）
# 它和 .lvgl_buf 一起落在 PSRAM 的 .ext_ram.data 段里（0x3c14xxxx）。
# 曾经试过自己加一段 SECTION_DATA_PROLOGUE 把它钉在 ext_dram_seg 起点，
# 结果落进 drom 的预留区（0x3c000000），开机 0.2 s 就在 lv_draw_rect 里
# CPU exception —— 这种"手写段名 + 猜内存区"的活交给默认脚本更安全。

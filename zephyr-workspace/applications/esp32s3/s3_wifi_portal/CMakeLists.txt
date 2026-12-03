cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(s3_wifi_portal)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# 三层结构不变（L2 服务 → L1 接口 → L0 平台，main 只编排顺序）。
# 源清单与迁出前一致，逐个列名而不是 GLOB：新增文件必须显式登记，
# 免得一个漏改的文件被悄悄编进来。
target_sources(app PRIVATE
	src/main.c
	# ---- L0 平台后端：OTA / 运行记账 / 云命令
	src/l0/cloud_ops.c
	src/l0/ops.c
	src/l0/ota.c
	src/l0/ota_cloud.c
	# ---- L1 接口层：HTTP 公共底座 / Wi-Fi API / 页面 / 开发者入口
	src/l1/api_dev.c
	src/l1/api_wifi.c
	src/l1/http_core.c
	src/l1/page.c
	src/l1/selftest.c
	src/l1/shell_cmds.c
	# ---- L2 服务层：凭据 / 扫描 / 链路 / SoftAP / DNS 劫持 / 出网自检 / 对时 / 灯
	src/l2/cred.c
	src/l2/dns_hijack.c
	src/l2/led_ctrl.c
	src/l2/led_status.c
	src/l2/netcheck.c
	src/l2/portal_ap.c
	src/l2/time_sync.c
	src/l2/wifi_link.c
	src/l2/wifi_scan.c
)

# include 顺序 = 层间依赖顺序，不要打乱：同名头以先出现的目录为准。
target_include_directories(app PRIVATE
	${APP_SRC}/l1
	${APP_SRC}/l2      # led_status / led_ctrl
	${APP_SRC}/l0
	${APP_SRC}
)

# HTTP server 的资源是"按服务名分组"的 iterable section，段名是动态拼出来的，
# 必须在应用里显式声明，否则链接期报 undefined reference。
zephyr_linker_sources(SECTIONS ${CMAKE_CURRENT_SOURCE_DIR}/sections-rom.ld)

# CHANGELOG

按 tag 记录"改了什么、实测变了什么"。数字口径：blackpill F411CE（512 KB / 128 KB），
Zephyr `4.5.99 @ 25851fa`，SDK 1.0.1。

## v1.3.2 — 2026-12-03

- 新增 **1200 bps touch** 入口：主机把 `2fe3:0005` 打开在 1200 bps 再关闭，0.6 s 后进 recovery（`2fe3:0004`）。
  实现依赖 `CONFIG_UART_USE_RUNTIME_CONFIGURE=y` + `SYS_INIT(POST_KERNEL, 60)` 注册 `usbd_msg` 回调。
- 新增出货档 `prj_ship.conf`：`CONFIG_RESET_ON_FATAL_ERROR=y`，无 8 s 窗口。
- 实测：boot 台架 79,304 B / 出货 79,176 B（60.41%）；signed app 119,460 B；`kernel panic` 后 0.55 s 自恢复。

## v1.3.1 — 2026-12-03

- 只改 `VERSION`（AC-7 强判据）：镜像头 `1/3/1`、`list`、横幅 `v1.3.1`、`app version` 四处同步。
- 实测：整包 118,919 B / 16.3 s；换版本号前后 hash 从 `cd b9 5c ed…` 变为 `7c 49 d4 c8…`。

## v1.3.0 — 2026-12-02

- MCUboot 单槽 overwrite + serial recovery 走板载 USB CDC（**raw 协议**，512 B/片）。
- 应用 console/shell 搬到 `cdc_acm_uart0`（`2fe3:0005`）；`dfu` 软入口（retained boot mode）。
- 崩溃现场改走 RTT + `LOG_BACKEND_RTT_MODE_OVERWRITE`（fatal 后 CDC 发不出字节）。
- 实测：整包 118,768 B（signed 118,920 B）/ 16.3 s；旧 base64 链路 75,628 B / 27.9 s。

## 更早

- 见 [`docs/zephyr/19-F411-OTA主线-RTT到双槽边界.md`](../../../docs/zephyr/19-F411-OTA主线-RTT到双槽边界.md) §12/§13
  与 [`20-F411-USB单线闭环-交接与验收.md`](../../../docs/zephyr/20-F411-USB单线闭环-交接与验收.md)。

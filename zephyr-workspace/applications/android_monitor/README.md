# Kharon Monitor — Android

自用远程监视器：灯光 / PC（MQTT）/ 云端 VPS / 近场 BLE。第一版是 WebView 外壳 + 原生 MQTT 桥接，安卓端不依赖 AndroidX。平时走 MQTT；PC 没有公网或 MQTT 不可用时，用「近场」页通过 nRF BLE 直连虚拟键鼠。

当前版本：`versionCode 7` / `versionName 0.6.1`。

> 2026-12-01 起，「近场」页不再放锁屏/静音/音量/关机等操作卡片；这些远程操作仍保留在 PC 页（MQTT）。近场只负责 BLE 连接和 HID 键鼠。

## 构建

本机已在 `.work\android` 装好 JDK 17 + Android SDK 35：

```powershell
Set-Location '<repo-root>\zephyr-workspace\applications\android_monitor'
$env:JAVA_HOME='<repo-root>\.work\android\jdk\jdk-17.0.21.1+2'
$env:ANDROID_HOME='<repo-root>\.work\android\sdk'
& '<repo-root>\.work\android\gradle\gradle-8.9\bin\gradle.bat' :app:assembleDebug
```

产物：

```text
app\build\outputs\apk\debug\app-debug.apk
```

`local.properties` 的 `sdk.dir` 指向本机 SDK；换机器要改。

## 安装

普通机型：

```powershell
adb install -r app-debug.apk
```

荣耀 MagicOS 会拒绝 `adb install -r`（`INSTALL_FAILED_ABORTED: User rejected permissions`），改用：

```powershell
adb push app-debug.apk /data/local/tmp/kharon.apk
adb shell pm install -r -g /data/local/tmp/kharon.apk
adb shell rm /data/local/tmp/kharon.apk
```

也可以把 `dist\KharonMonitor-v0.6.1.apk` 传到手机，用文件管理器安装（需允许“安装未知应用”）。

## 四个页面

- **灯光**：拖动色轮、HEX、总开关、亮度、8 个预设、P1–P8。命令 `d/s3-0001/down`，状态读 retained `d/s3-0001/up`。
- **PC**：PC agent 的 1 Hz MQTT 帧，5 秒内有效，过期显示离线。远程操作（锁屏/静音/音量/应用/关机）仍走 MQTT。
- **云端**：`sysmon/vps/vps-main/frame`，VPS 上 `kharon-sysmon.service` 每 1 秒发布。
- **近场（BLE）**：扫描并连接 `nice!nano sysmon`，使用整屏触控板 + 键盘 + 文字输入控制 PC。没有近场命令卡片。

## 近场虚拟键鼠

### 连接

1. 点「近场」→「扫描」→ 选 `nice!nano sysmon`。
2. 连接成功后状态变「已连接 / HID 就绪」；`断开` 释放 GATT，`退出` 回灯光页。
3. 如果扫描不到：先看板子 USB 是否还在、COM 是否枚举；再关开手机蓝牙或复位板子。板子被旧连接占住时不会广播。

### 竖屏

- 触控板在上，左键/右键/滚轮上/滚轮下在中，3×3 键盘在下，文字输入固定在卡片底部。
- 顶部导航和四个 tab 始终保留。

### 横屏

- 触控板铺满全屏；顶部导航、near 头部和列表隐藏。
- 键盘在**左下角**，左键/右键在**右下角**，都做成半透明玻璃悬浮底座；滚轮按钮隐藏，改用双指滑动。
- 文字输入条在顶部水平居中，宽度 `min(48%, 520px)`。
- 右上角「竖屏」按钮返回竖屏并恢复导航。
- 底部控制区离屏幕底边 48 px，避开荣耀系统手势条。

### 手势

- **单指**：移动鼠标；轻点（<320 ms 且未移动）发送左键单击。
- **双指上下滑**：滚动。两指平均 Y 每累计 16 CSS px 发一次 `wheel ±1`；下滑向下滚，上滑向上滚。
- 双指松开不会误触发左键单击。
- 双指滚动已写入 `setupBleHid()`，ADB 无法模拟双指，需真机手指实测。

## 文字输入

- **纯 ASCII**：直接走 HID `0x22`，不依赖 PC agent。
- **含中文/非 ASCII**：走 BLE 签名命令 `type`，由 PC agent 注入当前前台输入框。
- 长文本按 **最多 48 UTF-8 字节 / 16 个 Unicode 字符** 切片，每段间隔 260 ms；App 聚合每段 ACK，显示「已输入 i/n」，最后显示 `✓ typed ...`。
- 签名 JSON 固定开销约 160 B；`BleLink.sendCommand` 限制 `<=240 B`，固件 `pc_asm.json` 为 250 B，48 B 参数可稳定落在限制内。
- 等待超时按段数延长（`2200 + 300 * 段数` ms）；超时显示「未收到 PC 确认」。

**中文要真的落字，PC 侧必须同时满足：**

1. `KharonSysmon` 计划任务/`run_pc_agent.py` 正在跑，并且串口（当前 `COM21`）已打开；日志出现 `[ble-cmd] 近场命令通道已启动`。
2. PC 当前前台窗口里有**可输入的焦点输入框**（记事本、浏览器地址栏、聊天输入框等）。
3. 屏幕未锁屏、未停留在桌面；否则 `SendInput` 返回成功但文字没有落点。

PC agent 日志正常示例：

```text
串口已打开：COM21
[ble-cmd] 近场命令通道已启动
[ble-cmd] type ok=True typed 3 chars
[ble-cmd] type ok=True typed 2 chars
```

## BLE 协议

Service `6e400001-b5a3-f393-e0a9-e50e24dcca9e`：

| 特征值 | 用途 |
|---|---|
| `6e400002-…` | CMD，Write Without Response |
| `6e400003-…` | TX，Notify（96 B 监视帧分片） |
| `6e400004-…` | SNAP，Read（重连读最新完整帧） |
| `6e400005-…` | ACK，Notify（PC agent `KACK` 文本行） |

近场 HID 直接写 `6e400002`：

```text
0x20 [buttons][dx][dy][wheel]   鼠标；buttons 1=左,2=右
0x21 [mod][usage]               键盘单键 HID usage
0x22 [ASCII 1..19 B]            ASCII 文本
0x10 [total_lo][total_hi][json] 签名命令首包
0x11 [json]                     签名命令续包
```

`0x10/0x11` 收齐后固件写 USB CDC `KCMD <json>\n`；PC agent 执行后回 `KACK <json>\n`，固件通过 `6e400005` Notify 给手机。

USB 复合设备：CDC + Keyboard + Mouse，VID `2FE3` / PID `0006`；HID Keyboard `MI_02`、Mouse `MI_03`。

## PC agent

- 守护脚本：`applications\nrf52\sysmon_bridge\host\run_pc_agent.py`
- 实际 agent：`host\sysmon_agent.py --mqtt --host-id desktop --quiet`
- 启动脚本：`host\start_pc_agent.ps1`
- 配置：`host\sysmon_mqtt_pc.json`（首次从 `sysmon_mqtt_pc.example.json` 复制，含口令，不入库）
- 日志：`.work\android\pc_agent.log`
- 计划任务：`KharonSysmon`（登录自启，pythonw 隐藏运行）

`run_pc_agent.py` 不传 `--no-serial`，agent 启动时会自动找 nRF CDC；`--no-serial` 会关闭近场命令通道。串口重新枚举（例如 COM19 → COM21）时，旧进程会绑在失效端口，需要重启 agent。

## 已验证

- 2026-11-30：Windows BLE HID 键盘 PASS（WinForms 文本框收到 `kharon`）；鼠标 PASS（指针从 `(1462,329)` 移到 `(1462,413)`）。
- 2026-11-30：BLE 签名 `ping` 189 B 分 11 包写入，PC 执行后手机 ACK 收到 `pong`。
- 2026-12-01：荣耀 `DVD-AN00` 安装最新 APK；竖屏/横屏截图确认键盘左下、鼠标键右下、文字输入居中、触控板全屏。
- 2026-12-01：PC agent 日志确认中文 `type` 到达并注入：`typed 3 chars`、`typed 2 chars`。

## 已知限制

- HID 包不走 HMAC、不要求配对；能连上 BLE 的设备即可操作键鼠，安全边界待定。
- 中文依赖 PC agent 和前台焦点输入框；PC 锁屏/桌面无焦点时不会落字。
- BLE 被旧 GATT 连接占住时板子不广播，需要断开旧连接、关开手机蓝牙或复位板子。
- Debug 签名，只能自用；正式分发要 release keystore。
- 双指滚动没有 ADB 自动化验收，需真机手指验证。

## 相关文档

- `../nrf52/sysmon_bridge/README.md`：固件 GATT / HID / 编译烧录。
- `../nrf52/sysmon_bridge/host/README.md`：PC agent、计划任务、串口排查。

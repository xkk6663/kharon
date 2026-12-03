# host — PC 侧 agent（1 Hz 采样 + 串口 + BLE 命令通道）

```text
host/
├── sysmon_proto.py          96 B 帧编解码 + 分片/拼片（与固件逐字节一致）
├── sysmon_agent.py          采样 + 串口 + MQTT + 近场命令执行
├── run_pc_agent.py          守护进程（计划任务 KharonSysmon 用）
├── start_pc_agent.ps1       手动启动
├── sysmon_mqtt_pc.example.json  MQTT / cmd_key / allowed_apps 模板（复制为 sysmon_mqtt_pc.json 使用）
├── sysmon_mqtt_vps.example.json VPS 侧 MQTT 模板（复制为 sysmon_mqtt_vps.json 使用）
├── uf2_touch.py             从应用态请求进 UF2 bootloader
├── flash_uf2.ps1            touch → DXNICEBOOT → 写 UF2 → 等应用枚举
├── nrf_console.py           CDC 控制台日志
└── selftest.py              无硬件自检
```

## 安装

```powershell
python -m pip install psutil pyserial paho-mqtt
```

## 常驻

计划任务 `KharonSysmon` 登录自启，隐藏运行：

```text
pythonw.exe run_pc_agent.py
```

`run_pc_agent.py` 实际启动：

```text
sysmon_agent.py --mqtt --host-id desktop --quiet
```

**没有传 `--no-serial`**，所以 agent 同时开 MQTT 帧和 nRF CDC；`--no-serial` 只适合不需要近场键鼠的纯远程监视。

```powershell
Get-ScheduledTask -TaskName KharonSysmon
Get-ScheduledTaskInfo -TaskName KharonSysmon
Stop-ScheduledTask -TaskName KharonSysmon
Start-ScheduledTask -TaskName KharonSysmon
```

日志：`<repo-root>\.work\android\pc_agent.log`。

正常启动应看到：

```text
串口已打开：COM21
[ble-cmd] 近场命令通道已启动
[mqtt] connected, frame -> sysmon/pc/desktop/frame, cmd <- sysmon/pc/desktop/cmd
```

如果板子重新枚举（例如 COM19 → COM21），旧进程会绑在失效端口；日志会反复 `PermissionError` / `could not open port`，重启 `KharonSysmon` 即可。

## 近场命令

手机 App 把签名 JSON 经 BLE 分片、nRF CDC `KCMD <json>\n` 送到 agent；agent 校验后执行，回 `KACK <json>\n`。

命令白名单：

```text
ping / lock / mute / vol_up / vol_down
shutdown / restart / cancel_shutdown
open（只允许 allowed_apps 里的 calc / notepad / explorer）
type（中文/文本注入）
```

`type` 用 Win32 `SendInput` 的 `KEYEVENTF_UNICODE` 逐字注入当前前台窗口，支持中文，单条最多 2000 字符。

App 侧会把长中文按 **48 UTF-8 字节 / 16 字符** 切片，每段间隔 260 ms；PC agent 对每段返回 `typed N chars`。日志示例：

```text
[ble-cmd] type ok=True typed 3 chars
[ble-cmd] type ok=True typed 2 chars
```

**注意：`typed` 只代表 `SendInput` 成功，不代表目标程序真的接收。** 发中文前必须让 PC 前台有一个有光标的输入框；锁屏、桌面、无焦点窗口时文字没有落点。

## 调试

```powershell
# 没板子也能验证采样链路
python sysmon_agent.py --dry-run --frames 10

# 列出串口
python sysmon_agent.py --list

# 正常跑（自动找板子）
python sysmon_agent.py

# 查近场命令通道是否起来
Get-Content '<repo-root>\.work\android\pc_agent.log' -Tail 20
```

## 安全边界

`cmd_key` 是静态共享密钥，同时存在 PC 配置和 APK assets；只适合自用。公开分发前应改成服务端签发 token 或每设备密钥。BLE HID 包本身没有签名，能连上 BLE 的设备即可操作键鼠。

## 采样实现里已经避开的坑

| 坑 | 做法 |
|---|---|
| `cpu_percent(interval=1)` 卡 1 s | `interval=None` 两次差值，自己控节奏 |
| 首次调用恒为 0 | 启动先空采两次丢弃 |
| `process_iter` / `swap_memory` 偶发卡 5–10 s | 后台线程每 3 s / 20 s 刷新缓存，主循环只读缓存 |
| `disk_usage` 卡顿 | 只查固定分区，后台线程每 5 s 刷新 |
| COM 被占用 | 打不开就重扫，指数退避 1→5 s |
| USB 串口流控阻塞 | `dsrdtr=False, rtscts=False` |
| 16 逻辑核只有 8 根柱 | 按逻辑核顺序压成 8 组取平均；帧 76/77 带 logical/physical 核数 |

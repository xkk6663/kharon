# sysmon_bridge — nice!nano 的「PC 资源 → BLE」桥 + 虚拟键鼠

板子负责三件事：**收 96 B 帧 → 校验 → 按 MTU 分片 Notify**；**SNAP 读**（重连立刻有画面）；**近场 HID**（BLE 直连键鼠 + 中文命令转 CDC）。不采样、不计算、不存历史。

当前固件是 `sysmon_hid` 变体：USB 复合设备为 **CDC + Keyboard + Mouse**，VID `2FE3` / PID `0006`（CDC 当前 `COM21`）。

## 项目速览

| 项 | 内容 |
|---|---|
| 这是什么 | 一块 nice!nano（nRF52840），把 PC 的 CPU/内存/磁盘/top1 推到手机，同时把手机的手势变成 PC 键鼠 |
| 板 / 档位 | `promicro_nrf52840/nrf52840/uf2`；当前固件变体 `sysmon_hid` |
| 固件尺寸 | UF2 **266,240 B**；`zephyr.bin` 133,036 B；text 129,868 / data 3,160 / bss 45,063；RAM 48,223 B |
| USB | 复合设备 CDC + Keyboard + Mouse；VID `2FE3` / PID `0006` |
| BLE | 名 `nice!nano sysmon`；MTU 247；SNAP 96 B；服务 `6e400001-…` |
| 已验收 | HID 键鼠实机输入 `kharon` 通过；中文短句 `typed 3 chars` 级；PC HCI pcap 490 包 / 48 ATT 帧 |
| 未验收 | 30+ 字长中文、长稳 / 电池、Android HCI snoop |
| 版本 | `VERSION` = 0.1.0，仓 tag `v0.1.0`（内容等价于原工作区快照） |


```text
applications/nrf52/sysmon_bridge/
├── src/main.c              USB CDC / BLE GATT / HID 队列 / 近场命令分片
├── src/sysmon_proto.[ch]   纯 C 协议层（不含 Zephyr，可被主机单测直接编译）
├── prj.conf                新 USB 栈 / 单 BLE 连接 / CDC + HID
├── app.overlay             USB 复合设备 PID、HID 报告描述符
├── test/proto_test.c       主机侧单元测试（MinGW gcc）
├── test/run_host_test.ps1  C 单测 + Python 对拍，一条命令跑完
├── host/sysmon_agent.py    PC 采样 + 串口 + BLE 命令通道
├── host/run_pc_agent.py    守护进程（计划任务 KharonSysmon 启动）
├── host/replay.py          合成帧/录帧回放
├── host/sysmon_proto.py    Python 侧协议（与 C 逐字节一致）
└── miniprogram/            微信小程序（扫描/连接/拼帧/画图）
```

## 1. 上板前

```powershell
# 协议层：C 单测 + 与 Python 逐字节对拍
pwsh -NoProfile -File .\test\run_host_test.ps1

# PC 采样链路：没板子也能跑（只打印解码结果）
python .\host\sysmon_agent.py --dry-run --frames 10
```

期望：单测 19 项全 ok；dry-run 打印 `cpu/cores/mem/disk/top1`。

## 2. 编译与烧录

```powershell
$ide = '<repo-root>\kharon-ide'
$env:ZEPHYR_BASE = '...\zephyr-workspace\zephyr'
$env:PATH = "$ide\.deps\venv\Scripts;$env:PATH"
west build -p always -d build/sysmon_hid -b promicro_nrf52840/nrf52840/uf2 applications/nrf52/sysmon_bridge
```

产物：`build\sysmon_hid\zephyr\zephyr.uf2`（UF2 family `0xada52840`，nice!nano 出厂 bootloader 直接收）。

1. 双击复位 → 出现 `NICENANO` 盘 → 拖 `zephyr.uf2`。
2. 重新枚举后设备管理器应出现 `USB 串行设备 (COMxx)`、`HID Keyboard Device`、`HID-compliant mouse`。
3. 手机 nRF Connect 应看到 `nice!nano sysmon`，广播带服务 `6e400001-…`。

## 3. 近场 HID

App 直接写 CMD 特征值 `6e400002`（Write Without Response），固件解析后投 `hid_q`，由 `hid_thread` 调 Zephyr HID 上报：

```text
0x20 [buttons][dx][dy][wheel]   鼠标；buttons 1=左, 2=右；dx/dy 为 int8
0x21 [mod][usage]               键盘单键 HID usage；按下后固件自动释放
0x22 [ASCII 1..19 B]            ASCII 文本
```

- 鼠标移动/左右键已实测：Windows 指针从 `(1462,329)` 到 `(1462,413)`，`MOUSE_MOVED True`。
- 键盘已实测：WinForms 文本框收到 `kharon`，`KEYBOARD_HID=PASS`。
- 中文不走 HID：ASCII 也不支持中文；App 把中文拆成签名 `type` 命令，经 `0x10/0x11` 分片转 CDC，由 PC agent 用 `SendInput` 注入。
- HID 包没有 HMAC、不要求配对；能连上 BLE 的设备即可操作键鼠。

## 4. 近场命令分片

```text
0x10 [total_lo][total_hi][json...]   首包，total 为 JSON 总字节数
0x11 [json...]                       续包
0x03 [json...]                       单包直达（兼容旧客户端，短命令）
```

收齐后写 CDC：

```text
KCMD <json>\n
```

PC agent 回：

```text
KACK <json>\n
```

固件把 `KACK` 行按 MTU 分块 Notify 到 `6e400005-…`，手机按 `\n` 拼回一行。`pc_asm.json[250]`；签名 JSON 固定开销约 160 B，App 侧 `BleLink.sendCommand` 限制签名 JSON `<=240 B`。

## 5. GATT 表

| 特征值 | 属性 | 用途 |
|---|---|---|
| `6e400001-…` | Service | 广播里带 128-bit UUID，App 按它过滤 |
| `6e400003-…` | Notify | 96 B 主帧分片 `[seq][idx][cnt]+payload` |
| `6e400002-…` | Write (no resp) | HID `0x20/0x21/0x22`；签名命令 `0x10/0x11`；旧单包 `0x03` |
| `6e400004-…` | Read | 最新完整 96 B（重连后先读它） |
| `6e400005-…` | Notify | `KACK` 文本行（按 `\n` 拼） |

## 6. 本机闭环实测（2026-11-30）

- 板子枚举 `COM15`，BLE 名 `nice!nano sysmon`，广播服务 UUID `6e400001-…` 正确。
- 原 `sysmon` 监视固件（未含 HID）的干净构建 UF2 与已有 UF2 哈希一致；当前 `sysmon_hid` 变体是在同一协议层上增加 USB HID 复合设备。
- 协议自测 19 项全部通过（CRC、帧长、篡改拒收、MTU 23/185/247 拼片、C 侧逐字节对拍）。
- 合成帧 + 真实 `sysmon_agent` 两条路径都通过：8 帧收到 8 个完整 Notify，CRC 全 true；坏 CRC 帧未进 SNAP。
- CMD `0x01 0x03` 后 12 帧只收到 4 帧，调速生效；断连重连后 SNAP 仍读到 seq 11 的最后一帧。
- BLE HID 键鼠通过 Windows 端验证；中文 `type` 通过 PC agent 日志验证（`typed 3 chars` / `typed 2 chars`）。
- 未做：物理拔插 10 次、双指滚动真机手指验收、长时间 soak、电池/合盖场景。

## 7. 排查表

| 现象 | 先看 |
|---|---|
| 完全没设备 | 换**数据线**（很多 C 线只有电源）；换 USB 口 |
| 有串口但没 BLE | 串口输出里 `adv start failed` → 查 `bt_enable` 返回码 |
| 手机扫不到，但 USB 仍在 | 板子可能被旧 GATT 连接占住；断开旧连接/关开手机蓝牙/复位板子；PC `bleak` 扫描确认是否广播 |
| 连上没数据 | PC agent 是否在跑；`--dry-run` 能否打印 |
| 曲线跳 0 | 帧里 `cpu=0xFF` 表示「板子收到了但没有 PC 数据」 |
| 键盘/鼠标无反应 | 手机是否真的连上 `nice!nano sysmon`；HID 包是否走 `6e400002` |
| 中文无反应 | PC agent 串口是否打开、PC 前台是否有焦点输入框 |
| 频繁断 | 把抽帧间隔调到 2~3（减少 notify 压力） |

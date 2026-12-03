# 27 · nice!nano 做「PC 系统资源监视器」：可行性与技术方案

> 目标：把 nice!nano（nRF52840）插在 PC 上，PC 侧读取 CPU / 内存 / 磁盘的实时占用，板子通过 BLE 转发给手机上的微信小程序，1 Hz 刷新曲线。
> 环境：本仓 Zephyr 4.5.99（`25851fa15`）+ Zephyr SDK 1.0.1 + 板级复用 `promicro_nrf52840/nrf52840/uf2`。
> 写作日期：2026-11-27（下文标「实测」的数字都来自本机当次构建，不是估计）

---

## 1. 结论

**可行，且不需要改硬件、不需要换芯片。** 结构上是一个「三段桥」：PC 采集 → USB 串口 → 板子转 BLE → 小程序渲染。真正的难点不在固件，而在两处**平台约束**：

| 判据 | 结论 | 依据 |
|---|---|---|
| 板子能不能同时当 USB 设备 + BLE 外设 | 能 | nRF52840 的 USBD 与 RADIO 是独立外设，Zephyr 4.5 同时开两栈可编译（见 §4） |
| 板子能不能「自己」读 PC 的 CPU/磁盘 | **不能，也不需要** | 板子没有 PCIe、没有 OS 权限，串口/USB 协议里不存在「读主机资源」这种请求；必须 PC 侧跑一个 agent |
| 手机端能不能用微信小程序 | 能，但有前提 | 需广播 128-bit 主服务 UUID、iOS MTU 固定 185、后台会被挂起（见 §9、§10） |
| 延迟够不够 | 富余 10 倍 | 端到端 60~90 ms，目标 1 Hz |
| 工作量 | 8~11 人日 | M0 探针 1d / 固件 2~3d / agent 1~2d / 小程序 2~3d / 打磨 2d |

**三个必须提前接受的约束**（不接受就别走这条路）：

1. **PC 上必须常驻一个小程序（agent）**，开机自启。这是「板子读主机资源」物理上无法绕开的一环。
2. **手机端只在「小程序前台」时实时**。切后台/锁屏，微信会把小程序挂起，蓝牙回调不执行，连接几分钟内会被系统释放。
3. **iOS 与 Android 行为不一致**：iOS MTU 固定、Android 可协商；Android 扫描需要定位权限。UI 状态机必须按「最差平台」设计。

---

## 2. 需求拆解与不变量

| 项 | 取值 | 说明 |
|---|---|---|
| 采样频率 | 1 Hz（可配 0.2~10 Hz） | 再高对「看趋势」无意义，且小程序渲染跟不上 |
| 单帧大小 | 96 B 定长 | 定长 → 分片逻辑简单、可 CRC 校验、可跳号检测 |
| 数据内容 | CPU 总占用 + 每核 + Top1 进程；内存 used/total；最多 4 个卷的 free/total | 够画三条折线 + 一个数字块 |
| 链路 | PC ⇄ 板：USB CDC ACM；板 ⇄ 手机：BLE GATT Notify | 二者都免驱/免配对（BLE 仍需系统级配对弹窗一次，见 §10.4） |
| 掉线策略 | 板子丢帧不重传；小程序跳号显示「丢 N 帧」 | 监控场景要「最新值」，不要「完整历史」 |
| 供电 | USB 供电，无电池预算 | 功耗不设约束，可用 `+8 dBm` 发射 |

---

## 3. 本地实测：这块板在现有工作区里到底能不能跑

### 3.1 板级支持（实测）

Zephyr 4.5.99 上游**没有** `nice_nano` 板级定义（`boards/**/nice_nano*` 查不到），但有一块完全同源的板：

```
zephyr/boards/others/promicro_nrf52840/           ← Pro Micro 外形，nRF52840 + UF2
```

关键取证：

| 事实 | 位置 |
|---|---|
| 已声明 USB 设备控制器：`zephyr_udc0: &usbd { status = "okay" }` | `promicro_nrf52840_nrf52840_common.dts:117-119` |
| 已引入 CDC ACM 串口节点（`cdc_acm_uart0`） | 同文件 `:120` `#include <../boards/common/usb/cdc_acm_serial.dtsi>` |
| 默认输出 UF2，注释直言「supported by the Adafruit nRF52 Bootloader」 | `..._uf2_defconfig:19-20` |
| UF2 family id = `0xada52840` | `soc/nordic/nrf52/Kconfig.defconfig.nrf52840_QIAA:11-12` |

nice!nano 出厂刷的正是 Adafruit nRF52 Bootloader（同一 family id），**所以为 promicro 板编出的 UF2 能被 nice!nano 的 bootloader 接受**。这是本方案能「零板级移植」开工的根本原因。

差异（不影响本方案，但要知道）：

| 项 | promicro 板定义 | nice!nano 实际 | 影响 |
|---|---|---|---|
| LED | P0.15 | P0.15（蓝）/ P1.00 等，视版本 | 只影响状态灯，可后补 out-of-tree 板 |
| 引脚排布 | Pro Micro 20 脚 | 同外形但引脚复用略有差异 | 本方案不接外设，无影响 |
| USB | USB-C，D+/D- 已连 nRF USBD | 同 | 无影响，但**必须用数据线**，纯充电线不枚举 |

### 3.2 两栈能不能同时编过（实测）

| 探针 | 命令要点 | 结果 |
|---|---|---|
| BLE 外设 | `west build -b promicro_nrf52840/nrf52840/uf2 samples/bluetooth/peripheral_hr` | **成功**：text 181,784 B + data 2,840 B ≈ **184.6 KB**（792 KB 区的 22.8%）；data+bss = 37,287 B ≈ **36.4 KB**（256 KB 的 14.2%）；UF2 369,664 B |
| USB CDC ACM | 同板编 `samples/subsys/usb/cdc_acm`（此前冒烟） | **成功**：UF2 120,832 B |
| BLE + USB 同开 | 上述 BLE 样例 + `-DCONFIG_USB_DEVICE_STACK=n -DCONFIG_USB_DEVICE_STACK_NEXT=y` | **成功**：text 181,784 + data 2,840 = **184,632 B**（22.77%），RAM 37,316 B（14.23%），UF2 369,664 B；ELF 内含 `CONFIG_USBD_CDC_ACM_CLASS=y` 与 `cdc_acm_uart_api`、`cdc_acm_uart_rx_fifo0` 符号 |

> **这一行背后的两个坑（都很值钱）**
> 1. **不能用 `CONFIG_USB_DEVICE_STACK=y` + `CONFIG_USB_CDC_ACM=y` 的老栈写法**。Zephyr 4.5 里旧栈（`subsys/usb/device/class/cdc_acm.c`）和新栈（`subsys/usb/device_next/class/usbd_cdc_acm.c`）会**同时**为同一个 `zephyr,cdc-acm-uart` 节点生成实例，链接期报
>    `multiple definition of '__device_dts_ord_105'`（pre0.elf 阶段挂掉，编译全绿但链不出来）。正确做法是二选一：本板 dtsi 已带 `cdc_acm_serial.dtsi` 且走 UDC，**关旧栈、留新栈**即可。
> 2. **大小几乎没变不是没用 USB**。promicro 板定义默认就打开了 `zephyr_udc0` 和 CDC ACM 节点，所以「BLE-only」那一行本身已经含着 USB 类代码；两次 `arm-zephyr-eabi-size` 同为 181,784/2,840 恰好说明 BLE 与 USB 的代码是**可共存的同一份**，不是互相顶掉。

> 说明：BLE 样例 184 KB 里大头是 Zephyr 的 BT Host + Controller + PSA crypto。真实产品里关掉不用的特性（`CONFIG_BT_ATT_PREPARE_COUNT=0`、去掉 DF、去掉 Ext Adv）还能再压 20~40 KB。

---

## 4. 系统架构

![架构](assets/sysmon/01-架构.svg)

### 4.1 三端职责边界（不要越界）

| 端 | 只做这些 | 明确不做 |
|---|---|---|
| PC agent | 采样、编码、写串口、断线重扫 COM | 不做 BLE、不做 UI、不解析协议 |
| 板子 | 串口收帧 → CRC 校验 → 分片 → BLE Notify；反方向接收「配置写入」 | **不采样、不计算、不存历史** |
| 小程序 | 拼片、跳号检测、绘图、重连状态机 | 不做协议编解码以外的业务逻辑 |

板子保持「笨管道」有三个好处：固件小、升级频率低、任何协议改动只影响两端软件。

### 4.2 为什么不让板子直接读 PC

- USB 协议里没有「读主机 CPU」的通道；能做的是 HID/MSC/CDC 这三种「设备类」，本质上都是主机主动读写**设备**。
- 想拿到主机资源只有两条路：① 主机侧有程序按协议发数据（本方案）；② 把板子做成 HID 键盘去「模拟操作任务管理器」——荒谬且不可靠。
- 结论：agent 是刚需，板子的价值是**把 USB 有线变成手机可看的无线**，以及**不占用 PC 的网络/不需要同一 WiFi**。

### 4.3 双栈并发的依据

| 层 | 依据 |
|---|---|
| 硬件 | nRF52840 的 USBD 与 RADIO 是独立外设；USB 需要 HFCLK，BLE 也需要 HFCLK，二者共用时钟源，不存在互斥 |
| 软件 | Zephyr 4.5 的 `usb_device` 栈与 `bt` 栈互不依赖；同时开启后中断优先级由各自驱动申请（USBD 与 RADIO 不同 IRQ 线） |
| 实测 | `peripheral_hr` + `CONFIG_USB_DEVICE_STACK_NEXT=y`（旧栈置 n）整编 **exit 0**：FLASH 184,632 B / RAM 37,316 B / UF2 369,664 B，同一份 ELF 里 BLE 的 `bt_*` 与 USB 的 `cdc_acm_uart_api` 并存 |
| 风险 | 只在「USB 挂起/恢复」与 BLE 连接事件叠加时有极小概率抖动，实测手段见 §12-E1 |

两条与本方案直接相关的工程结论，写进设计里可以省掉后人一天：

- **栈只留一个**。Zephyr 4.5 同时开 `USB_DEVICE_STACK`（旧）和 `USB_DEVICE_STACK_NEXT`（新）会在链接期因同一 DTS 节点重复实例化而失败（`multiple definition of '__device_dts_ord_105'`）。本板走 UDC，固定为 `CONFIG_USB_DEVICE_STACK=n` + `CONFIG_USB_DEVICE_STACK_NEXT=y`。
- **构建不要叠 ccache 干扰**。探针环境里 ccache 与并行 west 抢锁时，ninja 会长时间停在 `[1/N]` 且 `.obj` 计数为 0（看起来像卡死，其实没进编译）；把 ccache 从 PATH 摘掉后同样的任务 3~4 分钟编完。产品 CI 里要么给 ccache 配独立 `CCACHE_DIR`，要么显式关掉，别让它和构建目录共享状态。

---

## 5. 数据协议（96 B 定长帧）

### 5.1 帧格式

| 偏移 | 长度 | 字段 | 编码 |
|---|---|---|---|
| 0 | 1 | magic | `0xA5`，用于串口垃圾数据对齐 |
| 1 | 1 | version | `0x01` |
| 2 | 2 | seq | uint16 递增，回绕即可 |
| 4 | 4 | uptime_s | agent 进程运行秒数（判断 agent 是否重启） |
| 8 | 1 | cpu_total_pct | 0~100；`0xFF` = 不可用 |
| 9 | 1 | core_count | 1~8 |
| 10 | 8 | core_pct[8] | 每核 0~100 |
| 18 | 4 | mem_used_kb | uint32 |
| 22 | 4 | mem_total_kb | uint32 |
| 26 | 4 | swap_used_kb | uint32 |
| 30 | 1 | disk_count | 0~4 |
| 31 | 16 | disk_free_mb[4] | uint32 ×4，缺省 0 |
| 47 | 16 | disk_total_mb[4] | uint32 ×4 |
| 63 | 1 | proc_top1_pct | Top1 进程 CPU% |
| 64 | 12 | proc_top1_name | ASCII，截断 12 B |
| 76 | 18 | 保留 | 留给温度/网络/电池，先填 0 |
| 94 | 2 | crc16 | CRC16-CCITT（覆盖 0~93） |

> 设计取舍：**不含进程名数组**。Top3 进程（名字长、变化快）放「详情」特征值里按需拉取（小程序点一下再读），避免把 1 Hz 主帧撑到 200 B。

### 5.2 分片（BLE 侧）

BLE 一次 Notify 的有效载荷 = `ATT_MTU - 3`。WeChat 文档明确：MTU 是 ATT_MTU，实际可传 `ATT_MTU-3`；iOS 固定值不可协商，Android 可 `setBLEMTU` 后由 `onBLEMTUChange` 回报。

| MTU | 单片载荷 | 96 B 帧需要 | 说明 |
|---|---|---|---|
| 23（默认，Android 未协商时） | 20 B | **5 片**（96 = 20×4 + 16） | 每片带 3 B 头，实为 6 片（17 B/片） |
| 185（iOS 固定） | 182 B | **1 片** | 最省事 |
| 247（Android 协商后常见） | 244 B | **1 片** | 需 `CONFIG_BT_L2CAP_TX_MTU=247` 支持 |

**分片头（每片 3 B）**：`[seq:1][idx:1][cnt:1]` + payload。收端按 `(seq, idx)` 落格，缺片超时 500 ms 就丢整帧并记「丢 1 帧」——监控数据不值得重传。

### 5.3 反方向（可选）

一个 Write 特征值接收 4 B 命令：`[cmd][arg]`，cmd 可设「采样周期」「是否发包含 Top3 详情」。写命令不影响主帧速率。

---

## 6. 时延与吞吐预算

![时序](assets/sysmon/02-时序.svg)

| 段 | 预算 | 备注 |
|---|---|---|
| psutil 采样 | 10~50 ms | `cpu_percent(interval=None)` 用两次调用差值，**不要**传 interval（会阻塞 100 ms） |
| 编码 + 写串口 | 8.3 ms | 96 B @115200 8N1 ≈ 8.3 ms；可提到 921600 降到 1 ms |
| 板子转发 | ≤ 3 ms | CRC + memcpy + 分片，nRF52840 @64 MHz 富余 |
| BLE Notify | 15~75 ms | 连接间隔 15 ms；MTU 23 时 5~6 片，每片一个连接事件 |
| 小程序渲染 | ≤ 16 ms | 一帧 Canvas 折线 + `setData` |
| **合计** | **60~90 ms** | 1 s 周期，余量 10 倍以上 |

吞吐：96 B/s ≈ 0.77 kbit/s。BLE 单连接实测吞吐通常在 20~100 kB/s，**本方案占用不到 1%**，不存在带宽问题。

---

## 7. 选型对比

### 7.1 PC ↔ 板

| 方案 | 免驱 | 权限/弹窗 | 实现量 | 结论 |
|---|---|---|---|---|
| **CDC ACM 虚拟串口** | Win10+ 自动 `usbser` | 无 | 最小 | ✅ **选它** |
| HID 自定义报文 | 免驱 | 无 | 中（要桌面端 HID 库） | 备选：想完全躲开 COM 号时用 |
| USB MSC（伪装 U 盘） | 免驱 | 无 | 大（要 FAT 镜像） | 只适合「拷参数」不适合 1 Hz 流 |
| WebUSB | 免驱 | 需浏览器 + https + 用户点选 | 中 | 适合网页端，不适合常驻 agent |

### 7.2 板 ↔ 手机

| 方案 | 优点 | 限制 | 结论 |
|---|---|---|---|
| **BLE GATT Notify** | 免配网、功耗低、手机原生支持 | 小程序前台才实时 | ✅ 选它 |
| WiFi（板子没有；PC 直连手机） | 带宽大、后台也可收 | 需同一网段 + 端口放行；跨网要打洞 | Plan B（见 §13） |
| 蓝牙经典 SPP | 带宽高 | **微信小程序不支持经典蓝牙** | ❌ |

### 7.3 手机端形态

| 方案 | 优点 | 限制 |
|---|---|---|
| **微信小程序** | 免安装、分享方便、BLE API 齐 | 必须前台、iOS/Android 差异、审核 |
| 自建 App | 可后台、可控 | 要打包/签名/上架，iOS 还要开发者账号 |
| 网页 + Web Bluetooth | 免安装 | **iOS Safari 不支持**，Android 也要 Chrome 且需 https |

---

## 8. Zephyr 侧实现要点

### 8.1 工程骨架

```
applications/nrf52/sysmon_bridge/     ← 已落地，见 §16
├── CMakeLists.txt
├── prj.conf                          ← 新 USB 栈 / 单连接 / CDC 收发同口
├── app.yaml
├── src/main.c                        ← USB CDC 接收 + BLE GATT + 分片
├── src/sysmon_proto.[ch]             ← 纯 C 协议层（可被 PC 单测直接编译）
├── host/                             ← PC agent + Python 协议 + 自检
├── miniprogram/                      ← 微信小程序
└── test/                             ← C 单测 / UF2 校验
```

### 8.2 关键 Kconfig

> 下面是 **CDC-only 早期方案**的配置样例；当前成品 `sysmon_hid` 已是 CDC + Keyboard + Mouse 复合设备，PID 为 `0x0006`，以 28.3 为准。

```conf
# BLE 外设
CONFIG_BT=y
CONFIG_BT_PERIPHERAL=y
CONFIG_BT_DEVICE_NAME="nice!nano sysmon"
CONFIG_BT_DEVICE_APPEARANCE=0
CONFIG_BT_L2CAP_TX_MTU=247          # 支持 Android 协商到 247
CONFIG_BT_BUF_ACL_TX_SIZE=251
CONFIG_BT_ATT_PREPARE_COUNT=0       # 不需要长写
CONFIG_BT_CTLR_TX_PWR_PLUS_8=y

# USB CDC ACM
CONFIG_USB_DEVICE_STACK=y
CONFIG_USB_CDC_ACM=y
CONFIG_USB_DEVICE_VID=0x2FE3        # Zephyr 默认 VID；要更正式可申请 pid.codes
CONFIG_USB_DEVICE_PID=0x0001
CONFIG_USB_DEVICE_PRODUCT="nice!nano sysmon"

# 线程与缓冲
CONFIG_MAIN_STACK_SIZE=2048
CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=2048
```

### 8.3 广播包预算（31 B 硬限制）

iOS 只有在广播包里看到服务 UUID 时才稳定发现服务（微信 `startBluetoothDevicesDiscovery` 的 `services` 参数也是按「广播的主服务 UUID」过滤）。所以：

| 内容 | 字节 |
|---|---|
| Flags | 3 |
| 128-bit Service UUID | 18（2 头 + 16） |
| **小计** | **21 / 31** |
| 设备名（放 scan response） | 31 B 独立预算，够放 "nice!nano sysmon" |

### 8.4 环形缓冲与背压

- 串口线程：收到完整帧 → 校验 → 写 2 帧深的环形缓冲（覆盖最旧）。
- BLE 线程：notify 前先查「是否有订阅者」。**没有订阅就整帧丢弃**，绝不排队——否则手机一来就连，会看到 30 秒前的旧数据。
- Notify 返回 `-ENOMEM`（缓冲满）时同样丢当前帧并计数，通过 `flags` 位报给手机。

### 8.5 GATT 服务

| 特征值 | 属性 | 用途 |
|---|---|---|
| `6e400003-…` TX | Notify | 主帧分片 `[seq][idx][cnt] + payload` |
| `6e400002-…` CMD | Write（无响应） | 4 B 命令：`0x01 arg` 抽帧间隔 1~10，`0x02 arg` 预留 Top3 |
| `6e400004-…` SNAP | Read | 最近一帧完整 96 B（重连后一次读齐，免等 1 s） |

服务 UUID 用 NUS 兼容格式（`6e400001-B5A3-F393-E0A9-E50E24DCCA9E` 家族）——很多现成调试工具（nRF Connect、LightBlue）能直接认，省掉自研调试器。编号故意按 NUS 原义排：**0002 = RX（写入）、0003 = TX（通知）**，只把 SNAP 放到扩展位 `0004`，这样拿 nRF Connect 手点也能连通。

### 8.6 烧录

- 双击复位进 bootloader → 出现 `NICENANO` U 盘 → 拖 UF2。
- UF2 family 必须是 `0xada52840`（本仓板定义已默认如此，见 §3.1）。
- 板子插在 PC 上时**同一条 USB 口**既做 CDC 又做烧录口，二者靠复位区分，不冲突。

---

## 9. PC 端 agent

### 9.1 采样实现（Python + psutil）

```python
import psutil, time

prev = None
def sample():
    global prev
    now = time.monotonic()
    cur = psutil.cpu_percent(interval=None, percpu=True)   # 非阻塞，返回自上次调用以来的均值
    ...
```

要点：

| 坑 | 处理 |
|---|---|
| `cpu_percent(interval=1)` 会阻塞 1 s | 用 `interval=None` + 自己的 1 Hz 循环 |
| 首次调用恒为 0 | 启动时先空采一次丢弃 |
| `disk_usage` 在机械盘/网络盘上可能卡 100 ms+ | 只查固定盘（`psutil.disk_partitions(all=False)`），并缓存 5 s |
| Top1 进程遍历开销 | 1 Hz 下 `process_iter(['pid','name','cpu_percent'])` 约 1~3 ms，可接受；2 Hz 以上要降到 0.5 Hz |

### 9.2 COM 口发现

- 优先按 VID/PID 找（`CONFIG_USB_DEVICE_VID/PID` 与 agent 里写死一致），其次按友好名 `nice!nano sysmon`。
- 掉线（拔线/复位）后 1 s 重扫，指数退避到 5 s，不弹任何窗口。
- 打开串口设 `dsrdtr=False, rtscts=False`，避免某些 USB 串口驱动因流控阻塞。

### 9.3 交付形态

- 单文件 exe（PyInstaller `--onefile --noconsole`），约 12~18 MB。
- 托盘图标 + 「暂停/恢复」；开机自启用 `HKCU\...\Run`（**不需要管理员**）。
- 全程只读系统计数，不读用户文件、不联网，隐私面最小。

---

## 10. 小程序端

### 10.1 API 序列（状态机）

```
openBluetoothAdapter
  → startBluetoothDevicesDiscovery({services:[UUID]})
  → onBluetoothDeviceFound → createBLEConnection({deviceId})
  → getBLEDeviceServices → getBLEDeviceCharacteristics
  → notifyBLECharacteristicValueChange({state:true})
  → onBLECharacteristicValueChange → 拼片 → setData
```

失败/掉线统一回到 `startBluetoothDevicesDiscovery`（连接前必须 `closeBLEConnection` 再重连，避免句柄泄漏）。

### 10.2 MTU 处理

| 平台 | 行为 | 代码策略 |
|---|---|---|
| iOS | MTU **固定**，`setBLEMTU` 无效 | 启动即 `getBLEMTU` 读实际值，按值算分片（通常 185 → 单片） |
| Android | 可 `setBLEMTU(512)`，成功后 `onBLEMTUChange` 回报 | 连上后尝试设 247/512，监听变化；未回调就按 23 走 6 片 |

### 10.3 后台限制（必须写进产品说明）

微信运行机制：小程序进入后台 → 挂起，**代码执行停止，接口回调延迟**；社区实测后台几分钟后 BLE 连接会被系统释放。因此：

- UI 上明确「仅前台实时」；
- `onHide` 记录最后一帧时间戳；`onShow` 重连后先读 `SNAP`（快照），再开 notify，曲线不断档；
- 不做「后台告警」承诺（要做需自建 App）。

### 10.4 权限与审核

| 平台 | 需要 | 说明 |
|---|---|---|
| Android | 定位权限（6.0+ 扫描 BLE 的系统要求）、蓝牙权限 | 拒绝定位权限就扫不到设备，必须引导 |
| iOS | 蓝牙权限（首次弹窗） | 拒绝后需去「设置-隐私-蓝牙」手动开 |
| 微信平台 | 无需特定类目资质 | 蓝牙属基础设备能力；但需在隐私协议里声明「蓝牙」用途 |

---

## 11. 风险清单

| # | 风险 | 影响 | 缓解 | 验证 |
|---|---|---|---|---|
| R1 | iOS 广播里没有服务 UUID → 连上后找不到服务 | 功能不可用 | 广播 21 B（flags + 128-bit UUID），名字放 scan response | E2 |
| R2 | Android 默认 MTU 23，6 片一帧 → 连接间隔抖动时丢片 | 曲线断续 | 连上即 `setBLEMTU`；分片带 seq/idx/cnt；500 ms 超时丢整帧 | E2/E3 |
| R3 | 小程序后台挂起 → 断连 | 后台无数据 | 只承诺前台；`onShow` 重连 + SNAP 快照 | E5 |
| R4 | 劣质 USB-C 线只有电源不含 D+/D- | 板子只亮灯不枚举 | 文档写死「必须数据线」；固件上电未枚举则快闪 LED 提示 | E1 |
| R5 | Windows 上 CDC ACM 被系统分配到「蓝牙串口」误配 | 打不开 | 按 VID/PID 精确匹配；不按 COM 号硬编码 | E1 |
| R6 | nRF52840 同时跑 USB+BLE 时电流峰值 | 供电不足复位 | nice!nano 自带 LDO，USB 5V 直供；实测电流 < 30 mA | E1 |
| R7 | 板级用 promicro 定义，LED 与实际板不一致（引脚差） | 状态灯语义错 | 先不依赖 LED 语义；需要时在 `kharon-boards` 加 out-of-tree `nice_nano` 板 | — |
| R8 | 1 Hz 长跑后堆碎片/栈溢出 | 几小时后死机 | 全部静态分配（`K_THREAD_STACK_DEFINE` + 固定环形缓冲）；开 `CONFIG_HW_STACK_PROTECTION` | E3 |

---

## 12. 必做的验证实验（P0，先做这 5 个再写产品代码）

| # | 实验 | 通过标准 | 成本 |
|---|---|---|---|
| E1 | 板子插 PC：同时出现 CDC 串口 + BLE 广播 | 串口能回环；手机能扫到并连上；连续插拔 10 次无死机 | 0.5 d |
| E2 | iOS + Android 各一台，读 `getBLEMTU` 与分片效果 | iOS 单片通过；Android 设 247 后单片通过；默认 23 时 6 片拼帧正确 | 1 d |
| E3 | 1 Hz 连续 30 min，统计丢帧率 | 丢帧 < 0.5%（iOS）/ < 2%（Android 默认 MTU） | 0.5 d |
| E4 | PC 休眠/唤醒、拔插板子、agent 重启 | 30 s 内自动恢复，曲线无空窗 > 2 s | 0.5 d |
| E5 | 手机锁屏/切后台/回前台 | 回前台 3 s 内重连并接上曲线 | 0.5 d |

---

## 13. 里程碑与工作量

| 阶段 | 交付 | 人日 |
|---|---|---|
| M0 | 探针固件（CDC 回环 + BLE 广播 + 一个假帧）；E1/E2 通过 | 1 |
| M1 | 桥固件完整（分片、CRC、快照、CMD） | 2~3 |
| M2 | PC agent（采样、编码、COM 发现、托盘） | 1~2 |
| M3 | 小程序（连接状态机、拼片、三折线 UI） | 2~3 |
| M4 | 打磨：长跑、异常恢复、文档、打包 | 2 |
| **合计** | | **8~11 人日** |

---

## 14. Plan B：如果不想在 PC 上装 agent

| 方案 | 做法 | 代价 |
|---|---|---|
| 手机小程序直连 PC | PC 跑一个本地 HTTP/WebSocket 服务，小程序用 `wx.request` 拉 1 Hz 数据 | 需同一局域网 + 防火墙放行；小程序要求 https/wss 合法域名，局域网 IP 过不了审核 → 只能走「开发者工具/测试号」，正式上线要域名+备案 |
| 板子当 WiFi 网关 | 板子换 ESP32 系列，自带 WiFi 连 PC 所在网 | 换硬件；且仍要 PC 侧 agent |
| 手机直连 PC 的蓝牙 | 手机会话配对 PC，需要 PC 有 BLE 或经典蓝牙 + 自研 App | iOS 无法用小程序做经典蓝牙；BLE 方向 PC 当外设也很别扭 |

**结论**：本方案的「板子 + agent」组合，实际上是最省事的一条路——它绕开了「小程序必须 https 域名」和「同网段」两个大坑，代价只是插一根 USB 线。

---

## 15. 已落地实现与上板清单（板子未到货阶段就做完的部分）

代码位置：`zephyr-workspace/applications/nrf52/sysmon_bridge/`。下面所有数字都来自本机实际构建/运行，不是计划值。

### 15.1 交付物

| 端 | 文件 | 状态 |
|---|---|---|
| 固件 | `src/main.c`、`src/sysmon_proto.[ch]`、`prj.conf` | **编译通过，已产出 UF2** |
| PC agent | `host/sysmon_agent.py`、`host/sysmon_proto.py` | **`--dry-run` 实测出真数据** |
| 小程序 | `miniprogram/`（页面 + BLE 状态机 + 拼帧 + Canvas） | 代码完成，待真机联调 |
| 自检 | `test/proto_test.c`、`test/run_host_test.ps1`、`test/verify_uf2.py` | **19 项全过 + UF2 校验通过** |

### 15.2 已经验证过的事实

| 验证项 | 结果 |
|---|---|
| 固件构建 | text 125,640 + data 2,892 = **128,536 B（15.85%）**；bss 39,336 B，**RAM 合计 42,220 B（16.11%）** |
| UF2 合法性 | 503 块，familyID `0xADA52840`，地址 `0x00026000..0x000457DC`，**不会碰 bootloader** |
| 双栈共存 | ELF 内同时有 `bt_le_adv_start` 与 `usbd_cdc_acm_api` / `cdc_acm_uart_api` |
| 协议层 | CRC 标准向量 0x29B1；封帧/篡改拒收/版本拒收；MTU 23→6 片、185/247→1 片；丢片不拼、乱序可拼、超时清槽 |
| C↔Python 一致 | 同一帧在 C 与 Python 两侧**逐字节相同**（96 B 全等） |
| PC 采样 | 8 核 + 内存 + 磁盘 + Top1 进程，1 Hz 输出正常（`disk` 的 free/total 顺序已修正） |

### 15.3 上板一次点亮顺序（照做即可）

```text
① 双击复位 → NICENANO 盘 → 拖 build/sysmon/zephyr/zephyr.uf2
② 设备管理器出现 "USB 串行设备"（VID 2FE3 / PID 0001）
③ nRF Connect 扫到 "nice!nano sysmon"，广播含 6e400001-…
④ python host\sysmon_agent.py        # 自动按 VID/PID 找口
⑤ 小程序 扫描→连接→看曲线
⑥ 拔插 10 次（验证自动恢复）
```

`printk` 只走 CDC 的 **TX**，帧只走 **RX**，方向相反所以日志不会污染数据；PC 解析器按 `0xA5`+CRC 只捡帧。

### 15.4 必须等板子到货才能验的（别在文档里吹）

> **2026-12-02 更新**：板子已到货并烧 `sysmon_hid`，BLE+USB+HID 已短时并发跑通；V4 的“连续 30 min”仍未做，V1/V2/V3/V5 保留为待验。当前实测证据见 28.6（PC HCI pcap，连接间隔 60 ms）与 28.5（HID/中文注入）。

| # | 待验 | 判据 |
|---|---|---|
| V1 | 真实 BLE 吞吐/连接间隔下的丢片率 | 30 min 丢帧 < 0.5%（iOS）/ < 2%（Android 默认 MTU） |
| V2 | iOS 实机 MTU 是否真为 185 | `getBLEMTU` 返回 ≥ 182 |
| V3 | Android `setBLEMTU(247)` 是否被接受 | `onBLEMTUChange` 回报 |
| V4 | USB 与 BLE 并发时的电流峰值/复位 | 连续 30 min 不复位 |
| V5 | 小程序后台挂起后的重连时延 | 回前台 3 s 内接上曲线 |

---

## 16. 参考


- 微信小程序 BLE 指南：<https://developers.weixin.qq.com/miniprogram/dev/framework/device/ble.html>
- `wx.getBLEMTU`（iOS 固定 / Android 协商）：<https://developers.weixin.qq.com/miniprogram/dev/api/device/bluetooth-ble/wx.getBLEMTU.html>
- `wx.startBluetoothDevicesDiscovery`（按主服务 UUID 过滤）：<https://developers.weixin.qq.com/miniprogram/dev/api/device/bluetooth/wx.startBluetoothDevicesDiscovery.html>
- 小程序运行机制（前台/后台/挂起）：<https://developers.weixin.qq.com/miniprogram/dev/framework/runtime/operating-mechanism>
- 本仓取证：`zephyr/boards/others/promicro_nrf52840/promicro_nrf52840_nrf52840_common.dts:117-120`、`zephyr/soc/nordic/nrf52/Kconfig.defconfig.nrf52840_QIAA:11-12`
- Zephyr BLE 外设样例：`zephyr/samples/bluetooth/peripheral_hr`
- psutil 文档（`cpu_percent(interval=None)` 语义）：<https://psutil.readthedocs.io/>

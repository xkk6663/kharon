# 28 · Zephyr 蓝牙与 USB

> **本组定位（2026-11-27，2026-12-02 实机校准）**：26/27 号文把 nRF52840 的「无线 DAP」和「BLE 资源监视器」讲透了，但两块能力（**BLE 协议栈**、**USB 设备栈**）本身没有独立教程。本组把它们补成**通用章节**：换成任何一块 nRF52 板、甚至 S3 的 BLE，都能照着做。
>
> **2026-12-02 校准**：nice!nano 已到货并烧 `sysmon_hid`。BLE 广播/连接、GATT 枚举、MTU 247、SNAP 96 B、USB CDC（当前 COM21）与 HID 键鼠均已实测；中文经 PC agent 注入也有 `typed N chars` 回包。新增 28.5（HID 应用）与 28.6（抓包）；28.6 已用电脑蓝牙的 BTHPORT ETW 抓出真实 HCI/ATT pcap。
>
> **证据口径**
>
> | 标记 | 含义 | 本组用在哪 |
> |---|---|---|
> | ✅ 构建实测 | 本机真编译出 ELF/UF2，数字来自 `arm-zephyr-eabi-size` / 文件大小 | 全部尺寸、Kconfig 组合、双栈共存 |
> | ✅ 实机（S3） | S3 真实烧录 + 串口/扫描输出 | S3 的 BLE 广播（17 组，428,452 B，RSSI -32~-40） |
> | ✅ 实机（本板） | nice!nano 真实烧录 + 手机/PC 观察 | 广播、GATT、MTU、SNAP、HID、中文、COM21 |
> | ✅ 实机（PC HCI） | Windows BTHPORT ETW → pcap，Wireshark 解析 | 28.6：490 HCI / 48 ATT，MTU 247，96 B SNAP |
> | 📖 专项待测 | 代码成立，但特定场景未做 | 隔墙 RSSI、长时间 soak、双指滚动的自动化验收 |

---

## 组内章节

| 章节 | 讲什么 | 读完能干什么 |
|---|---|---|
| [28.1 BLE 协议栈与广播](28.1-BLE协议栈与广播.md) | controller/host 分层、最小 Kconfig、**31 B 广播包怎么花**、地址与广播参数 | 让板子被手机扫到，并知道为什么扫不到 |
| [28.2 GATT 服务与 Notify](28.2-GATT服务与Notify.md) | 服务/特征值定义宏、**属性表下标陷阱**、CCC、MTU 协商、notify 与分包 | 自己定义服务，稳定往外推 1 Hz 数据 |
| [28.3 USB 设备栈与 CDC ACM](28.3-USB设备栈与CDC-ACM.md) | 新栈（device_next）装配四步、描述符、IAD code triple、CDC 收发、UF2 烧录口 | 插上电脑就有串口，且能和 BLE 同时跑 |
| [28.4 双栈共存 · 时延与实测](28.4-双栈共存-时延与实测.md) | 两个栈为什么能共存、Kconfig 冲突的唯一解法、缓冲/线程、时延预算、构建假死 | 把"USB + BLE"做成一个可交付的产品而不是 demo |
| [28.5 BLE HID 键鼠与中文注入](28.5-BLE-HID键鼠与中文注入.md) | HID 队列、`0x20/0x21/0x22` 包、触控手势、中文切片与 PC agent | 把 GATT 服务做成真正能操作 PC 的键鼠 |
| [28.6 BLE 抓包：Wireshark 与 HCI Snoop](28.6-BLE抓包实战-Wireshark与HCI-Snoop.md) | 空口/GATT/HCI 三层、bleak、btsnoop、nRF Sniffer、**Windows BTHPORT ETW 实抓**、Wireshark 实机截图、过滤器 | 独立判断广播、GATT、Notify 哪一层出问题 |

---

## 一、这两块能力在 Zephyr 里的位置

```
应用（你的 main.c）
  ├─ bluetooth API：bt_enable / bt_le_adv_start / bt_gatt_notify
  │     └─ host（GAP / GATT / SM，开源，subsys/bluetooth/host）
  │           └─ controller（LL / HCI，nRF 上是 Zephyr 自带 controller，不用 SoftDevice）
  │                 └─ RADIO 外设 + HFCLK
  └─ usbd API：usbd_init / usbd_enable / usbd_register_all_classes
        └─ device_next（新栈，subsys/usb/device_next）
              └─ UDC 驱动（drivers/usb/udc，nRF 上是 nrfx USBD）
                    └─ USBD 外设 + HFCLK
```

三条结论先记住：

1. **BLE 的 controller 也是开源的**。nRF52 上不需要 Nordic SoftDevice 那一套二进制；`CONFIG_BT` 打开就是 Zephyr 自己的链路层。这和 ESP32 必须补乐鑫 blob 完全相反（见 17 组）。
2. **USB 和 BLE 共用 HFCLK，但不共用外设**：USBD 与 RADIO 是两条独立中断线，这是后面"双栈共存"能成立的硬件前提。
3. **两套 API 都在 `include/zephyr/` 下，不需要碰 nRF 寄存器**。本组所有代码只依赖 Zephyr 公共头文件。

---

## 二、可跑性矩阵（这台机器上真实能做到哪一步）

| 能力 | S3（有板） | nRF52840（本板） | 依据 |
|---|---|---|---|
| BLE 广播 + 连接 | ✅ 已烧录验证 | ✅ 已烧录验证 | S3：`peripheral` 428,452 B；nRF：`nice!nano sysmon` 广播，PC 扫到 RSSI -54 |
| GATT 自定义服务 + Notify | ✅ 同上 | ✅ 实机 | nRF：MTU 247，服务枚举 + SNAP 96 B，详见 28.2 / `assets/gatt-dump-2026-12-02.txt` |
| USB CDC ACM 虚拟串口 | —（S3 走 USB-Serial-JTAG） | ✅ 实机 | nRF：VID 2FE3/PID 0006，CDC 当前 COM21 |
| BLE + USB 同时开 | — | ✅ 实机 | COM21 打开的同时手机连 BLE，HID 键鼠与 96 B 帧并存 |
| USB HID 键鼠 | — | ✅ 实机 | Windows 键盘 `kharon` PASS、鼠标移动 PASS |
| 手机端联调 | ✅（S3 线外） | ✅ 实机 | Android App + 中文 `type` ACK；近场页见 Android README |

---

## 三、命令速查（本组用到的全部命令）

```powershell
# 环境（每次新开终端都要）
$ws  = 'C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace'
$ide = 'C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide'
$env:ZEPHYR_BASE = "$ws\zephyr"
$env:PATH = "$ide\.deps\venv\Scripts;$env:PATH"
$env:EXTRA_ZEPHYR_MODULES = [Environment]::GetEnvironmentVariable('EXTRA_ZEPHYR_MODULES','User')

# BLE 最小样例（验证 host/controller 能编）
west build -p always -d build\_probe\ble_hr -b promicro_nrf52840/nrf52840/uf2 `
  zephyr\samples\bluetooth\peripheral_hr

# USB CDC 最小样例
west build -p always -d build\_probe\cdc -b promicro_nrf52840/nrf52840/uf2 `
  zephyr\samples\subsys\usb\cdc_acm

# 本仓成品：BLE + USB 双栈
west build -p always -d build\sysmon_hid -b promicro_nrf52840/nrf52840/uf2 `
  applications\nrf52\sysmon_bridge

# 看尺寸 / 看符号（确认"东西真的编进去了"）
& "$env:ZEPHYR_SDK_INSTALL_DIR\gnu\arm-zephyr-eabi\bin\arm-zephyr-eabi-size.exe" build\sysmon_hid\zephyr\zephyr.elf
& "$env:ZEPHYR_SDK_INSTALL_DIR\gnu\arm-zephyr-eabi\bin\arm-zephyr-eabi-nm.exe" build\sysmon_hid\zephyr\zephyr.elf | Select-String 'bt_le_adv_start|usbd_cdc_acm'

# 校验 UF2 能不能被 nice!nano 的 bootloader 收
python applications\nrf52\sysmon_bridge\test\verify_uf2.py build\sysmon_hid\zephyr\zephyr.uf2
```

> 依赖检查：`$env:ZEPHYR_SDK_INSTALL_DIR` 若为空，直接写死 `C:\Users\xiao1\zephyr-sdk-1.0.1`。本机 `west` 在 `kharon-ide\.deps\venv\Scripts\west.exe`，不在系统 PATH 里。

---

## 四、本组实测数字总表（一张表看完规模）

| 构建 | FLASH | RAM | UF2 | 说明 |
|---|---|---|---|---|
| `peripheral_hr`（纯 BLE） | 184,624 B（22.8%） | 37,287 B（14.2%） | 369,664 B | 含 Host+Controller+PSA crypto |
| `cdc_acm`（纯 USB） | — | — | 120,832 B | 只证明枚举链路 |
| BLE + USB 同开（样例） | 184,632 B | 37,316 B | 369,664 B | 与纯 BLE 几乎相同：板级 dtsi 本来就把 CDC 编进去了 |
| `sysmon`（旧监视版） | 128,536 B（15.85%） | 42,220 B（16.11%） | 257,536 B | 去掉 HR/配对/DFU 后反而更小 |
| **`sysmon_hid`（当前成品）** | **129,868 B（16.0%）** | **48,223 B（18.4%）** | **266,240 B** | **加 USB HID 复合设备后的实机镜像**；`zephyr.bin` 133,036 B；COM21 + BLE 并存 |

两条读表经验：

- **"同开"不会让体积翻倍**。BLE 大头是 host + 控制器 + crypto，USB CDC 只多几 KB。
- **RAM 才是先撞墙的那个**。本组成品 42 KB 里，线程栈（2×1 KB + main 3 KB）、BLE host 缓冲、USB 消息池各占一块；256 KB 的 nRF52840 还很宽裕，但换到 nRF52832（64 KB）就要精算。

---

## 五、八条坑总表（详细展开在各章）

| # | 坑 | 后果 | 一句话解法 | 详见 |
|---|---|---|---|---|
| 1 | 广播里塞设备名 + 128-bit UUID | 超过 31 B，`bt_le_adv_start` 返回错误 | 名字放 scan response（另有 31 B） | 28.1 |
| 2 | `BT_L2CAP_TX_MTU` 用默认值 | 默认 **23** → 一次 notify 只能带 20 B | 要单片发 96 B 必须设 247 | 28.2 |
| 3 | `bt_gatt_notify` 传错属性下标 | 数据发到 CCC 上，手机收不到 | 值属性是 `attrs[2]`（服务/声明/值/CCC 四段） | 28.2 |
| 4 | `BT_GATT_CCC` 权限只给 READ | 手机写不进订阅位，永远不 notify | `READ \| WRITE` | 28.2 |
| 5 | 同时开 `USB_DEVICE_STACK` 与 `..._NEXT` | 链接期 `multiple definition of '__device_dts_ord_105'` | 只留新栈（旧栈 4.5 已标 DEPRECATED） | 28.3 |
| 6 | 新栈只 `usbd_init` 不 `usbd_enable` | 设备不枚举 | 无 VBUS 检测的板子必须显式 enable | 28.3 |
| 7 | 4.x 里把 `uart_irq_update()` 当返回值用 | 编译报 `void value not ignored` | update 返回 void，改为"每次中断 ACK 一次" | 28.3 |
| 8 | 构建目录里混 ccache 与并行 west | ninja 停在 `[1/N]`、`.obj` 为 0，像卡死 | 把 ccache 从 PATH 摘掉 | 28.4 |

---

## 六、学习顺序（建议 5 天）

| 天 | 做什么 | 判定"过了" |
|---|---|---|
| 1 | 读 28.1，编 `peripheral_hr`，用 nRF Connect 看广播 | 能看到名字 + 服务 UUID，能连上 |
| 2 | 读 28.2，把 `sysmon_bridge` 的服务表换成自己的 UUID，read/notify 各跑一次 | 手点 read 能拿到 96 B，notify 能持续收到 |
| 3 | 读 28.3 + 28.4，插上电脑确认 CDC 串口与 BLE 同时活着 | 设备管理器有 COM21、手机同时能连 |
| 4 | 读 28.5，手机发鼠标/键盘/中文，PC 上验落点 | 指针动、字母出、中文有 ACK；知道中文为什么要 PC agent |
| 5 | 读 28.6，分别用 bleak、电脑 ETW、手机 HCI snoop 各抓一次（至少跑通一种） | 能指出 ADV_IND / CONNECT_IND / Write Command / Notify 各在哪一层；知道电脑 HCI 抓不到手机空口 |

---

## 七、和 26 / 27 号文的关系

| 文档 | 视角 | 本组怎么用它 |
|---|---|---|
| [26 无线 DAP 读解](../26-nRF52840无线DAP-协议栈源码读解.md) | **别人怎么写**（私有 2.4G，不是 BLE） | 对照"自己写射频帧层"和"用 Zephyr BLE 栈"的差别 |
| [27 nice!nano 资源监视器](../27-nice-nano-BLE系统资源监视器-可行性与技术方案.md) | **一个完整产品**（PC→USB→BLE→小程序） | 本组是它的"教材版"：27 讲怎么落地，本组讲每一块为什么这么做 |

读法建议：**先本组，再 27**。27 里的每个决定（96 B 帧、6 片、SNAP 快照）在本组都能找到依据。

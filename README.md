<div align="center">

# Kharon

**Zephyr 硬件 / 固件 / 工具链工作区**

把代码从 PC 摆渡到板子，再把板子的数据摆渡回手机和 PC。

![Zephyr RTOS](https://img.shields.io/badge/Zephyr-RTOS-6A5ACD?style=flat-square)
![nRF52840](https://img.shields.io/badge/nRF52840-nice!nano-00A86B?style=flat-square)
![ESP32-S3 / S31](https://img.shields.io/badge/ESP32-S3%20%2F%20S31-Korvo-E7352C?style=flat-square)
![STM32F1 / F4](https://img.shields.io/badge/STM32-F1%20%2F%20F4-03234B?style=flat-square)
![BLE + USB HID](https://img.shields.io/badge/BLE%20%2B%20USB-HID-0A66C2?style=flat-square)
![Windows + pwsh 7](https://img.shields.io/badge/Windows%2011-pwsh%207-0078D4?style=flat-square)

[快速开始](#快速开始) · [仓库结构](#仓库结构) · [实机状态](#当前实机状态) · [文档地图](#文档地图) · [Git 工作流](#git-工作流) · [已知边界](#已知边界)

</div>

---

## 这是什么

Kharon 是一个面向 **Zephyr** 的实机工作区：一边做 nice!nano（nRF52840）、ESP32-S3/S31、STM32F1/F4 的板级项目，一边把踩过的坑写成能复现的教程和证据。

当前最完整的产品线是 **BLE 近场键鼠 + USB HID**：

- Android App 把触控 / 键盘手势写成自定义 GATT 包；
- nice!nano 固件把 BLE 包转成 USB Keyboard / Mouse；
- 中文不直接走 HID，而是 BLE 分片 → USB CDC → PC agent → `SendInput`。

这条链路已经在 Windows 上跑通：BLE 广播、GATT、MTU 247、96 B SNAP、USB CDC（`COM21`）、HID 键鼠和中文注入都有实机记录。

## 为什么只有两个仓

源码一共两个仓，`git clone --recursive` 一次就全在手：

| 仓 | 内容 |
|---|---|
| **`kharon`**（本仓，固件仓） | `zephyr-workspace/applications/`（24 个应用目录）、`kharon-boards`（板级 DTS/defconfig）、`elab-app-common`（共享层 OTA/存储/呼吸灯）、`docs/`（教程与验收证据）、`kharon-manifest`（west 清单）、根 README 与 `ARCHITECTURE.md` |
| **`kharon-ide`**（子模块，工具仓） | CLI、驾驶舱、烧录 runner、`.deps`（venv / ccache / 工具链缓存） |

为什么这样切：改一行 DTS、抽一个共享能力、补一篇文档，绝大多数时候和应用代码是同一次改动——分开成 6 个仓就要各自提交 + 回根仓再提交一次指针，单人开发时这笔税没有任何收益。IDE 留着独立是因为它带 Python venv 和前端产物、发布节奏与固件无关、坏了也不影响编译。

> 分层（平台 / 板级 / 共享 / 应用 / 工具 / 文档）与"打开任一应用目录第一屏就看得懂"的门面标准见 [`ARCHITECTURE.md`](ARCHITECTURE.md)。2026-12-03 试过两个极端（8 个项目仓、六层各一仓），都当天回滚，记录在该文档 §12。

### 应用目录索引

`zephyr-workspace/applications/` 下每个目录就是一个独立项目；全部由本仓跟踪，不单独建仓：

| 目录 | 版本 | 打开能看到什么 |
|---|---|---|
| `stm32f4/f411_rtt` | 1.3.2 | MCUboot serial recovery + CDC console，一根 USB 线烧录/看日志/`dfu` 软入口，全套实测数字 |
| `nrf52/sysmon_bridge` | 0.1.0 | nRF52 三合一 HID（键盘/媒体/鼠标）+ BLE sysmon + 0.71″ 屏 |
| `nrf52/kharon_probe` | — | SWD 探针诊断件（不是产品） |
| `esp32s3/s3_wifi_portal` | 0.1.0 | ESP32-S3 WiFi 配网门户 |
| `esp32s3/kharon_lcd` | 0.1.0 | ESP32-S3 整机：LCD / LED / OTA / MQTT / portal |
| `esp32s31/korvo_apps` | 0.1.0 | ESP32-S31-Korvo-1 整机应用 |
| `android_monitor` | 0.1.0 | Android 端 sysmon 看板（真实配置只留 example） |
| `stm32g4/ct117e_board_test` | 0.1.0 | CT117E-M4 板载基础驱动（LCD / 按键 / LED / ADC / 频率捕获 / I2C / SPI NOR / USB CDC） |
| `stm32g4/ct117e_can_node` | 0.1.0 | 从板测工程复制的 CAN 应用基座；基础驱动保留，CAN 尚未启用 |

其余实验/脚手架目录同在此树下，见 `applications/README.md`。每个目录的 `README.md` 首屏写"这块板替你做了什么、现在到哪一步"。

## 一眼看懂链路

```mermaid
flowchart LR
  subgraph PC["PC / Windows"]
    MON["PC 采样<br/>CPU / 内存 / 磁盘 / top1"]
    AG["PC agent<br/>sysmon_agent.py"]
    IN["键盘 / 鼠标输入"]
  end

  subgraph BOARD["nice!nano / nRF52840"]
    FW["sysmon_hid<br/>BLE + USB 复合设备"]
  end

  subgraph PHONE["Android"]
    APP["KharonMonitor<br/>BLE GATT 客户端"]
  end

  MON --> AG
  AG -->|"USB CDC / COM21 · 96 B 帧"| FW
  FW -->|"BLE Notify · 6e400003"| APP
  APP -->|"BLE Write · HID 0x20 / 0x21 / 0x22"| FW
  APP -->|"BLE Write · 中文分片 0x10 / 0x11"| FW
  FW -->|"USB HID"| IN
  FW -->|"USB CDC · KCMD"| AG
  AG -->|"SendInput"| IN
```

两条路径要分清：

- **HID 路径**：手机 → BLE → 板子 → USB HID → Windows，适合字母、鼠标和快捷键。
- **中文路径**：手机 → BLE → 板子 → USB CDC → PC agent → `SendInput`，因为 HID usage 本身不承载中文。

## 仓库结构

```text
kharon/
├── README.md
├── .gitmodules
├── .gitignore
├── firmware/                         # nRF52840 bootloader / UF2 恢复镜像
│   ├── DXNICEBOOT_CURRENT_20260730.uf2
│   ├── update-nice_nano_bootloader-0.9.2_nosd.uf2
│   ├── update-nice_nano_bootloader-0.9.2_nosd.hex
│   └── flash_nrf52840.ps1
├── kharon-ide/                       # 子模块（唯一的独立仓）：IDE / CLI / Web 驾驶舱
├── zephyr-workspace/                 # west topdir（其余全部由本仓跟踪）
│   ├── applications/                 # 各芯片族应用源码（23 个目录）
│   ├── docs/                         # Zephyr 教程与实机证据
│   ├── kharon-boards/                # 自研板 Zephyr module（构建时用 EXTRA_ZEPHYR_MODULES 挂入）
│   ├── elab-app-common/              # OTA / 存储 / 同步等公共层（同上）
│   ├── kharon-manifest/              # west 清单（west.yml / f411-usb.yml / sysmon.yml）
│   ├── patches/                      # 树内补丁
│   ├── zephyr/                       # west 产物，可重建，忽略
│   ├── modules/                      # west 模块闭包，可重建，忽略
│   ├── build/                        # 构建目录，忽略
│   └── _archive/                     # 本机历史归档，忽略
├── .work/                            # 本机临时构建 / 抓取 / 调试产物，忽略
└── KharonMonitor-debug.apk           # Android 调试包，构建产物，忽略
```

### 唯一的子模块

| 路径 | 仓库 | 职责 |
|---|---|---|
| `kharon-ide/` | [kharon-ide](https://github.com/xkk6663/kharon-ide) | Zephyr IDE / CLI / Web 驾驶舱：构建、烧录、串口、调试、工作区识别 |

板级（`kharon-boards`）、公共层（`elab-app-common`）、文档（`docs`）、清单（`kharon-manifest`）都已并在本仓里，
**不再是子模块**——改它们和应用代码是同一次提交，不再需要回根仓补指针。它们的旧仓 `.git` 备份在
`C:\Users\xiao1\Desktop\ELAB\_kharon-repo-backup-20261203\merge-2repo\`。

`zephyr/`、`modules/`、`bootloader/`、`tools/`、`build/` 都是可重建的 west / 构建产物，不进版本库。

### 编译前要设的环境

因为板级与公共层不再是 west project，Zephyr 的自动模块发现看不到它们，必须显式挂进去：

```powershell
$ws = "<你 clone 的 kharon>\zephyr-workspace"
$env:ZEPHYR_BASE           = "$ws\zephyr"
$env:ZEPHYR_TOOLCHAIN_VARIANT = "zephyr"
$env:ZEPHYR_SDK_INSTALL_DIR   = "C:\Users\xiao1\zephyr-sdk-1.0.1"
$env:EXTRA_ZEPHYR_MODULES  = "$ws\kharon-boards;$ws\elab-app-common"
```

`kharon` CLI 的 provider 会自动设置这几项；直接手敲 `west build` 时才需要自己设。
（`EXTRA_ZEPHYR_MODULES` 与 `ZEPHYR_EXTRA_MODULES` 二者在 Zephyr 4.5 里都认，内部会合并。）

## 硬件与应用矩阵

| 芯片族 | 代表应用 | 当前状态 |
|---|---|---|
| **nRF52840 / nice!nano** | `nrf52/sysmon_bridge` | 当前成品线：BLE + USB CDC + HID 键鼠，已实机跑通 |
| **ESP32-S3** | `esp32s3/s3_wifi_portal` | 教程主线；实际板目标是 `esp32s3_korvo`，上游 `esp32s3_devkitc` 在树里但不接这块板 |
| **ESP32-S31 / Korvo-1** | `esp32s31/korvo_shell`、`korvo_lab`、`korvo_apps` | 上游主干没有该 SoC，依赖本地 `pr-s31` 分支；作为附录 A |
| **STM32F411** | `stm32f4/f411_rtt` | **单线 USB 开发闭环**：MCUboot serial recovery（`2fe3:0004`）+ 应用 CDC console（`2fe3:0005`），一根线完成烧录 / 日志 / shell / 崩溃取证；另见 `f411_breath`、`f411_hwpwm`、`f411_modbus` |
| **STM32F103** | `stm32f1/f103_breath` | 同厂商换系列迁移练习，已跑通 |
| **Android / PC 仿真** | `android_monitor`、`app_sim` | App 与 PC 侧联调入口，配合 `sysmon_bridge` 使用 |

<details>
<summary><strong>展开全部应用清单</strong></summary>

| 芯片族 | 应用 | 用途 |
|---|---|---|
| `nrf52/` | `sysmon_bridge/` | nice!nano BLE + USB HID 桥；当前成品 `sysmon_hid` |
| `nrf52/` | `kharon_probe/` | nRF52840 单板能力探针 |
| `esp32s3/` | `blinky_s3/` | S3 最小点灯 |
| `esp32s3/` | `input_btn/` | IO45 按键与 input 子系统 |
| `esp32s3/` | `kharon_lcd/` | S3 LCD 显示实验 |
| `esp32s3/` | `korvo_wifi/` | S3 Wi-Fi 基础实验 |
| `esp32s3/` | `s3_wifi_portal/` | APSTA 配网门户 |
| `esp32s31/` | `korvo_shell/` | Korvo-1 shell 工程 |
| `esp32s31/` | `korvo_lab/` | GPIO / I2C / ADC / WS2812 实验台 |
| `esp32s31/` | `korvo_apps/` | RGB + 四键 + 功放应用 |
| `esp32s31/` | `korvo_sys/` | 系统层 / 温度 / 随机数 / 看门狗 |
| `esp32s31/` | `korvo_nvs/` | NVS 持久化实验 |
| `esp32s31/` | `korvo_periph/` | Korvo 外设组合实验 |
| `stm32f4/` | `f411_breath/` | F411 呼吸灯，Kharon 第一个闭环工程 |
| `stm32f4/` | `f411_dac_adc/` | DAC / ADC 实验 |
| `stm32f4/` | `f411_hwpwm/` | 硬件 PWM |
| `stm32f4/` | `f411_modbus/` | Modbus 从站 |
| `stm32f4/` | `f411_rtt/` | 单线 USB：MCUboot serial recovery + CDC console + `dfu` + 1200 bps touch |
| `stm32f1/` | `f103_breath/` | F103 呼吸灯迁移练习 |
| `android_monitor/` | Android App | BLE 近场监控 / HID 手势入口 |
| `app_sim/` | PC 仿真 | Android 前的 MQTT / BLE / 灯光三页仿真 |
| `_template/` | 模板 | 新应用骨架 |

完整说明见 [`zephyr-workspace/applications/README.md`](zephyr-workspace/applications/README.md)。

</details>

每个应用自带 `CMakeLists.txt`、`prj.conf`、`src/`，需要板级差异时放 `boards/*.overlay`。公共能力优先走 `elab-app-common`，板级真相走 `kharon-boards`，不要在应用里复制整块板级。

## 快速开始

### 前置条件

- **Windows 11 + PowerShell 7**：当前实机基线；Linux / macOS 没有作为主路径验收。
- **Git**：根仓库是 private，clone 需要 `xkk6663` 账号权限，未登录会看到 404。
- **Python 3.10+**：PC agent、pcap 转换脚本和部分构建辅助使用。
- **Zephyr SDK 1.0.1**：按目标板安装 `arm-zephyr-eabi`、`xtensa-espressif_esp32s3_zephyr-elf`、`riscv64-zephyr-elf`；版本事实以 [`18-现状校准`](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/18-现状校准-2026-11-20.md) 为准。
- **探针 / 数据线**：STM32 用 DAP-Link；nice!nano 用能传数据的 USB 线，很多 C 线只有电源。

### 1. 克隆工作区

```powershell
git clone --recursive https://github.com/xkk6663/kharon.git
cd kharon\zephyr-workspace

# manifest 就在本仓里（kharon-manifest/），不需要单独 clone
west init -l kharon-manifest
west update

# 子模块只有 kharon-ide 一个；没拉全时补一次
git -C .. submodule update --init --recursive
git -C .. submodule status        # 应只有 1 条，前面没有 '-' 或 '+' 标记
```

### 2. 走 Kharon IDE（推荐先体检）

```powershell
cd kharon-ide
Copy-Item config\host.local.yaml.example host.local.yaml
notepad host.local.yaml          # 只填本机 SDK / gdb / openocd 路径；此文件不入库

.\kharon.cmd bootstrap --check   # 只读体检：缺什么、下一步跑什么
.\kharon.cmd where               # 看当前实际路径
.\kharon.cmd ws --app ..\zephyr-workspace\applications\stm32f4\f411_breath
.\kharon.cmd run -p f411_breath --steps doctor,build
.\kharon.cmd cockpit
```

`bootstrap` 有两套通道：

- 默认 `learning`：跟随上游 + 全量 `west update`，适合学 Zephyr；
- `--pinned`：只拉清单里的 6 个模块并钉住 manifest commit，适合 CI / 复现。

### 3. 纯 west 路线

```powershell
cd zephyr-workspace
$env:PATH = (Join-Path $PWD '..\kharon-ide\.deps\venv\Scripts') + ';' + $env:PATH

west topdir
west list

# nice!nano / nRF52840：当前成品
west build -p always -d build\sysmon_hid -b promicro_nrf52840/nrf52840/uf2 applications\nrf52\sysmon_bridge

# ESP32-S3：按实际板目标替换
west build -p always -d build\s3_wifi_portal -b esp32s3_korvo applications\esp32s3\s3_wifi_portal

# STM32F411：板目标与探针配置以 19 号文 / kharon-ide 为准
west build -p always -d build\f411_breath -b <board> applications\stm32f4\f411_breath
```

`west topdir` 应输出 `...\zephyr-workspace`；`ZEPHYR_BASE` 应指向 `...\zephyr-workspace\zephyr`。旧文章里的 `west\zephyr`、`west\modules` 是历史写法，当前统一用 `zephyr\`、`modules\`。

### 4. 烧录

| 板子 | 方式 |
|---|---|
| nice!nano / nRF52840 | 双击复位，出现 `NICENANO` 盘，把 `build\sysmon_hid\zephyr\zephyr.uf2` 拖进去 |
| ESP32-S3 | `west flash --esp-device COMx`，串口按实际设备替换 |
| STM32F411 / F103 | DAP-Link + OpenOCD；cfg 与 runner 见 19 号文和 `kharon-ide` |
| STM32F411（`f411_rtt`） | **不接探针**：`dfu` / 1200 bps touch / 台架档 8 s 窗口进 MCUboot recovery，用 `tools\ota` 的 SMP 客户端灌 `zephyr.signed.bin`；细节见 [`f411_rtt/README.md`](zephyr-workspace/applications/stm32f4/f411_rtt/README.md) |

> 不要跨板照抄 `COMx`、board target 和烧录参数。教程里每条命令都标了对应板子和串口。

### 5. 五分钟验收

| # | 检查 | 通过标准 |
|---|---|---|
| 1 | `git submodule status` | 1 条记录（kharon-ide）有 commit，前面没有 `-` / `+` |
| 2 | `west topdir` | 指向 `zephyr-workspace` |
| 3 | 构建 `sysmon_bridge` | 生成 `build\sysmon_hid\zephyr\zephyr.uf2`，UF2 family `0xada52840` |
| 4 | 插上 nice!nano | 设备管理器出现 CDC 串口（当前 `COM21`）+ `HID Keyboard Device` + `HID-compliant mouse` |
| 5 | 手机 nRF Connect | 扫到 `nice!nano sysmon`，广播带服务 `6e400001-…` |
| 6 | PC agent dry-run | `python .\host\sysmon_agent.py --dry-run --frames 10` 能打印 `cpu/cores/mem/disk/top1` |

第 6 条在应用目录里执行：

```powershell
cd zephyr-workspace\applications\nrf52\sysmon_bridge
python .\host\sysmon_agent.py --dry-run --frames 10
```

## 当前实机状态

| 项 | 实测值 |
|---|---|
| 板子 | nice!nano（`promicro_nrf52840/nrf52840/uf2`） |
| 当前固件 | `applications/nrf52/sysmon_bridge` → `sysmon_hid` |
| 镜像 | UF2 `266,240 B`；`zephyr.bin` `133,036 B`；text `129,868 B` / data `3,160 B` / bss `45,063 B`；RAM `48,223 B` |
| USB | VID `2FE3` / PID `0006`；复合设备 CDC + Keyboard + Mouse；CDC 当前 `COM21` |
| BLE | 名称 `nice!nano sysmon`，地址 `DE:2F:A9:**:**:**`（公开文档不写完整地址） |
| GATT | 自定义服务 `6e400001-…`；TX `0003`、CMD `0002`、SNAP `0004`、ACK `0005` |
| MTU / SNAP | 连接 MTU `247`；SNAP `96 B` 单片可读 |
| 抓包 | PC HCI pcap `490` 个 HCI 包、`48` 个 ATT 帧；连接间隔 `60 ms`；Wireshark 实机截图见 28.6 |
| HID | Windows 键盘输入 `kharon` 通过；鼠标移动通过 |
| 中文 | PC agent 日志有 `typed 3 chars` / `typed 2 chars` 级证据；30+ 字长尚未单独验收 |

### GATT 与近场协议

| 特征值 | 属性 | 用途 |
|---|---|---|
| `6e400001-…` | Service | 广播里带 128-bit UUID，App 按它过滤 |
| `6e400003-…` | Notify | 96 B 主帧分片 `[seq][idx][cnt] + payload` |
| `6e400002-…` | Write (no resp) | HID `0x20/0x21/0x22`；中文命令 `0x10/0x11`；旧单包 `0x03` |
| `6e400004-…` | Read | 最新完整 96 B，重连后先读它 |
| `6e400005-…` | Notify | `KACK` 文本行，按 `\n` 拼回 |

| 首字节 | 含义 | 路径 |
|---|---|---|
| `0x20` | 鼠标：`buttons/dx/dy/wheel` | BLE → USB HID |
| `0x21` | 键盘单键：`mod/usage`，按下后固件自动释放 | BLE → USB HID |
| `0x22` | ASCII 文本，1–19 B | BLE → USB HID |
| `0x10` / `0x11` | 中文签名 JSON 首包 / 续包 | BLE → USB CDC → PC agent |
| `0x03` | 旧客户端单包命令 | BLE → USB CDC |

完整 UUID、打包格式和排查表见 [`sysmon_bridge/README.md`](zephyr-workspace/applications/nrf52/sysmon_bridge/README.md)。

### STM32F411：一根 USB 线闭环

`applications/stm32f4/f411_rtt` 是 F411 上的第二条产品线：不接探针，只插板载 USB，
就能完成「烧录 → 日志 → shell → 崩溃取证」。

| 项 | 实测值 |
|---|---|
| 分区 | `boot 128 KB @0x0` + `slot0 384 KB @0x20000`（单槽 overwrite；512 KB 做不出双槽 / 回滚） |
| 身份 | boot `2fe3:0004`（"F411 MCUboot CDC"）/ app `2fe3:0005`（"F411 app console"），厂商串 `kharon` |
| 当前版本 | `1.3.2`（`VERSION` 是唯一来源；镜像头、`list`、横幅、`app version` 四处同源） |
| 当前板上 | **出货档**：boot `79,176 B`（60.41%）、signed app `119,460 B`、`RESET_ON_FATAL_ERROR=y`、无 8 s 窗口 |
| 台架档 | `sysbuild/mcuboot_bench.conf`：`WAIT_FOR_DFU=y` + 8 s 窗口，boot `79,304 B` |
| 灌包速度 | raw 协议、512 B/片：**119,463 B / 16.3 s ≈ 7.3 KB/s**（base64 时代 75,628 B / 27.9 s） |
| 进 recovery | `dfu` 命令 **0.57 s**；1200 bps touch **0.6 s**；KEY(PA0)+窗口 8.69 s |
| 启动 / 自恢复 | 出货档 boot→app **0.55 s**；`kernel panic` 后 **0.55 s** 自恢复（uptime 归零） |
| 验收 | AC-0~AC-9 全 PASS；判据与排障见 [20 号文](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/20-F411-USB单线闭环-交接与验收.md) |

三条边界写在这里，免得被当成"已解决"：

- **serial recovery 只能写 `slot0`**，写不了 bootloader —— 换 boot 必须接 DAP；
- **RTT 不是一根线**：它是 SWD 读 RAM，只在 fatal 之后（CDC 已发不出字节）才用；
- 签名默认是 MCUboot 自带的 **demo 密钥**，出货前必须换成自己的。

## 文档地图

| 想做什么 | 先读 | 说明 |
|---|---|---|
| 第一次上手 Zephyr | [教程总目录](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/README.md) → [18 现状校准](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/18-现状校准-2026-11-20.md) → 00–05 | 先搞清板子、版本、路径，再装环境、拿代码、编译、烧录 |
| BLE / USB / HID | [28 组总览](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/README.md) | 广播、GATT、CDC、双栈、HID、抓包，一条线走完 |
| nRF 资源监视器 | [27 号文](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/27-nice-nano-BLE系统资源监视器-可行性与技术方案.md) + [sysmon_bridge](zephyr-workspace/applications/nrf52/sysmon_bridge/README.md) | 产品方案 + 当前落地固件 |
| 无线 DAP 协议栈 | [26 号文](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/26-nRF52840无线DAP-协议栈源码读解.md) | 37 个源文件、帧层 / 射频状态机 / 虚拟盘读解 |
| OTA / 双槽 / 回滚 | [19 号文](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/19-F411-OTA主线-RTT到双槽边界.md) + [22 号文](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/22-公网OTA全量验收-2026-11-26.md) | F411 单槽 OTA 主线，以及 S3 公网全量验收 |
| **一根 USB 线开发 F411** | [20 号文](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/20-F411-USB单线闭环-交接与验收.md) → [`f411_rtt/README.md`](zephyr-workspace/applications/stm32f4/f411_rtt/README.md) | MCUboot serial recovery 走板载 CDC、应用 console、`dfu` / 1200 bps touch、崩溃现场；含 AC-0~AC-9 与 P1~P17 |
| 跨芯片迁移 | [15 组](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/15-Zephyr跨芯片/README.md) | S31→S3、ESP32→F411、F411→F103 三次换芯片 |
| 命令速查 | [zephyr-cli-guide](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/zephyr-cli-guide.md) | 终端进环境、west 命令、build/flash/debug、四族对照 |
| IDE / 驾驶舱 | [Kharon IDE 全览](https://github.com/xkk6663/kharon-ide/blob/main/docs/tutorials/00-项目全览与架构解读.md) | 构建、烧录、串口、调试和驾驶舱操作 |
| 工作区说明 | [`zephyr-workspace/README.md`](zephyr-workspace/README.md) | west topdir、目录职责、构建入口、归档规则 |
| **仓库分层 / 新项目放哪** | [`ARCHITECTURE.md`](ARCHITECTURE.md) | 六层模型、依赖方向、仓粒度三条判据、manifest 锁版本、新项目 6 步、反模式与迁移路径 |

### 28 组：Zephyr 蓝牙与 USB

| 章节 | 讲什么 | 读完能做什么 |
|---|---|---|
| [28.1 BLE 协议栈与广播](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/28.1-BLE协议栈与广播.md) | controller / host 分层、最小 Kconfig、31 B 广播预算 | 让板子被手机扫到，并知道为什么扫不到 |
| [28.2 GATT 服务与 Notify](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/28.2-GATT服务与Notify.md) | 服务 / 特征值宏、属性表下标、CCC、MTU、分包 | 自己定义服务，稳定推 1 Hz 数据 |
| [28.3 USB 设备栈与 CDC ACM](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/28.3-USB设备栈与CDC-ACM.md) | 新栈装配四步、描述符、CDC 收发、UF2 烧录口 | 插上电脑就有串口，并能和 BLE 同时跑 |
| [28.4 双栈共存 · 时延与实测](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/28.4-双栈共存-时延与实测.md) | 共用 HFCLK、Kconfig 冲突、缓冲 / 线程、时延预算 | 把 USB + BLE 做成可交付产品，而不是 demo |
| [28.5 BLE HID 键鼠与中文注入](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/28.5-BLE-HID键鼠与中文注入.md) | HID 队列、`0x20/0x21/0x22`、触控手势、中文切片 | 把 GATT 服务做成真正能操作 PC 的键鼠 |
| [28.6 BLE 抓包实战](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/28.6-BLE抓包实战-Wireshark与HCI-Snoop.md) | 空口 / GATT / HCI 三层、bleak、btsnoop、nRF Sniffer、Windows BTHPORT ETW | 独立判断广播、GATT、Notify 哪一层出问题 |

建议阅读顺序：

1. **00 → 18 → 01**：先确认板子、版本和路径。
2. **02 → 03 → 04**：装环境、拿代码、编出第一个镜像。
3. **05**：烧进去，看到 `*** Booting Zephyr OS ***`。
4. **10 的阶段 0–4**：读 sample、最小程序、配工程、摸硬件、多线程。
5. **11 → 12 → 13 → 14**：驱动、组件、应用层、系统层按需查。
6. **28**：BLE / USB 主线；**27** 是把这条线做成完整产品的方案。

## 抓包与证据

28.6 里的两类证据不要混为一谈：

| 证据 | 位置 | 说明 |
|---|---|---|
| **PC HCI pcap** | `docs/zephyr/28-Zephyr蓝牙与USB/assets/pc-hci-ble-2026-12-02.pcap` | Windows BTHPORT ETW 抓电脑自己的 HCI / ATT，共 490 个 HCI 包、48 个 ATT 帧 |
| **Wireshark 实机截图** | `docs/zephyr/28-Zephyr蓝牙与USB/assets/wireshark-packet-list-2026-12-02.png` | Wireshark 4.6.10，过滤器 `btatt`，Frame 374 的 96 B SNAP `Read Response` |
| **Npcap 安装坑截图** | `docs/zephyr/28-Zephyr蓝牙与USB/assets/npcap-silent-install-2026-12-02.png` | Npcap 1.85 免费版 `/S` 静默安装会报 “only supported in Npcap OEM” |

关键帧：

- Frame 155：广播 `nice!nano sysmon`，RSSI -43 dBm；
- Frame 187：连接建立，handle `0x0202`，连接间隔 60 ms；
- Frame 208 / 219：MTU 527 / 247 协商；
- Frame 374：96 B SNAP `Read Response`。

边界：

- **电脑蓝牙只能抓自己的 HCI**，抓不到手机 ↔ 板子的原始空口。
- 原始空口需要第二块 nRF52840 刷 nRF Sniffer，或手机 HCI snoop；Android HCI snoop 尚未在 Honor 真机验收。
- Wireshark 实时网卡抓包受 Npcap / USBPcap 限制；离线读 pcap 不受影响，Windows ETW 路线可用。
- HCI pcap 中途截取时可能弹 “Packet size exceed current ATT_MTU”，以 `btatt.value` 完整值为准。

## Kharon IDE / 驾驶舱

<p align="center">
  <img src="./assets/cockpit-f411-hwpwm-top.png" alt="Kharon 驾驶舱：F411_HWPWM 全量构建 217 步通过，烧录 runner jlink" width="860">
</p>

<p align="center">
  <sub>驾驶舱上半屏：F411_HWPWM 全量构建 217 步通过，构建日志与烧录状态在同一视图。</sub>
</p>

驾驶舱和 CLI 共用同一份内核状态，常用入口：

```powershell
.\kharon.cmd bootstrap --check
.\kharon.cmd where
.\kharon.cmd ws --app ..\zephyr-workspace\applications\<family>\<app>
.\kharon.cmd run -p <product> --steps doctor,build
.\kharon.cmd cockpit
```

增量复用也可以从驾驶舱直接看到：同参数第二次构建会走 `ninja: no work to do`，命令覆盖和产物状态仍然可见。

## 配置与安全

运行配置里的 MQTT 口令和 `cmd_key` **不入库**。以下运行配置已被 `.gitignore` 忽略，但本机保留：

```text
applications/android_monitor/app/src/main/assets/monitor_config.json
applications/app_sim/monitor_config.json
applications/nrf52/sysmon_bridge/host/sysmon_mqtt_pc.json
applications/nrf52/sysmon_bridge/host/sysmon_mqtt_vps.json
```

同目录有对应模板：

```text
applications/android_monitor/app/src/main/assets/monitor_config.example.json
applications/app_sim/monitor_config.example.json
applications/nrf52/sysmon_bridge/host/sysmon_mqtt_pc.example.json
applications/nrf52/sysmon_bridge/host/sysmon_mqtt_vps.example.json
```

首次拿到仓库后从模板复制并填写：

```powershell
Copy-Item applications\android_monitor\app\src\main\assets\monitor_config.example.json `
  applications\android_monitor\app\src\main\assets\monitor_config.json

Copy-Item applications\app_sim\monitor_config.example.json `
  applications\app_sim\monitor_config.json

Copy-Item applications\nrf52\sysmon_bridge\host\sysmon_mqtt_pc.example.json `
  applications\nrf52\sysmon_bridge\host\sysmon_mqtt_pc.json

Copy-Item applications\nrf52\sysmon_bridge\host\sysmon_mqtt_vps.example.json `
  applications\nrf52\sysmon_bridge\host\sysmon_mqtt_vps.json
```

安全边界：

- 不要提交真实 MQTT 密码、`cmd_key` 或带口令的日志；如果配置曾进入公共远端，按已泄露处理并轮换。
- **HID 通道没有 HMAC，也不要求配对**；能连上 BLE 的设备即可操作键鼠。当前只适合可信近场，产品化前优先加配对 / 白名单 / 超时。
- 抓包文件和截图可能含本机路径、设备地址或网络信息，提交前先检查。

## Git 工作流

根仓库是伞形快照，五个子仓库各自有历史和远端。常用检查：

```powershell
git status -sb
git submodule foreach --recursive "git status -sb"
```

修改某个子仓库后，先在该仓库提交、推送，再回根仓库更新指针：

```powershell
git -C kharon-ide add -A
git -C kharon-ide commit -m "fix: ..."
git -C kharon-ide push

git add kharon-ide
git commit -m "chore: bump kharon-ide"
git push
```

批量拉取子模块（现在只有 kharon-ide）：

```powershell
git submodule update --init --recursive
git submodule foreach --recursive "git pull --ff-only"
```

HTTPS 推送如果遇到 `schannel: failed to receive handshake`，本机走代理时可以临时加：

```powershell
git -c http.proxy=http://127.0.0.1:7890 -c http.version=HTTP/1.1 push
```

代理地址按自己的环境替换；不要把本机代理配置写进仓库。

提交前确认没有把以下内容带进来：

```text
build/  dist/  .gradle/  local.properties  *.apk  .work/  _archive/
monitor_config.json  sysmon_mqtt_pc.json  sysmon_mqtt_vps.json
```

## 已知边界

| 边界 | 说明 |
|---|---|
| S31 不在上游主干 | `esp32s31` 依赖本地 `pr-s31` 分支；文档里的 S31 结论都以该分支为前提 |
| Android HCI snoop 未验收 | Honor 真机尚未完成 Android HCI snoop 采集 |
| 30+ 字长中文未单独验收 | 当前只有 `typed 3 chars` / `typed 2 chars` 级短句证据 |
| Wireshark 实时抓包受限 | Npcap / USBPcap 限制；离线 pcap、Windows ETW 可用 |
| HID 无配对 / 无 HMAC | 只适合可信近场；产品化前需要补安全边界 |
| 长稳 / 电池 / 合盖未测 | 物理拔插 10 次、双指滚动真机、长时间 soak 还没做 |
| F411 无双槽 / 无回滚 | 512 KB 装不下双槽（swap 每槽需 ≥2 个擦除扇区），升级是单槽 overwrite |
| F411 bootloader 不能用一根线换 | serial recovery 只写 `slot0`；换 boot 必须接 DAP |
| F411 签名是 demo 键 | `root-ec-p256.pem` 随 MCUboot 模块分发，出货前必须换 |
| 根仓库是 private | clone 需要账号权限；子仓库是否公开以各自设置为准 |

### 下一步优先级

1. 轮换曾进入公共远端的 MQTT 口令和 `cmd_key`，同步 App / PC agent。
2. 补 Android HCI snoop 真机验收。
3. 补 30+ 字长中文注入验收。
4. 给 HID 通道加配对 / 白名单 / 超时。
5. 做长稳、电池和合盖场景。

## 约定

- 应用路径统一为 `applications/<family>/<app>/`，每个应用自带 `CMakeLists.txt`、`prj.conf`、`src/`。
- 板级差异放 `boards/*.overlay`；板级真相进 `kharon-boards`，公共能力进 `elab-app-common`。
- 文档里的尺寸、时延、抓包结论必须能追溯到实测；README 只做汇总，冲突以 18 章和专题文为准。
- 构建产物、APK、临时日志、真实配置不进 Git。

## 相关入口

- [Kharon 根仓库](https://github.com/xkk6663/kharon)（private）
- [Zephyr 教程总目录](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/README.md)
- [28 组：Zephyr 蓝牙与 USB](https://github.com/xkk6663/kharon-docs/blob/main/zephyr/28-Zephyr蓝牙与USB/README.md)
- [Kharon IDE](https://github.com/xkk6663/kharon-ide)
- [工作区说明](zephyr-workspace/README.md)
- [应用索引](zephyr-workspace/applications/README.md)

---

<div align="center">
<sub>最后更新：2026-12-03 · 版本事实以 18 号文《现状校准》为准；F411 单线闭环以 20 号文为准</sub>
</div>

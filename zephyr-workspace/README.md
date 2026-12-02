# zephyr-workspace

这是 Kharon 的 **west topdir**，也是所有 Zephyr 应用、板级和工作区文档的落点。

```text
zephyr-workspace/
├── zephyr/              # west 产物，可重建，忽略
├── modules/             # west 模块闭包，可重建，忽略
├── bootloader/          # west 产物，忽略
├── tools/               # west/工具产物，忽略
├── build/               # 构建目录，忽略
├── applications/        # 我们的应用源码
├── kharon-boards/       # 自研板 module（独立 git）
├── kharon-manifest/     # west 清单与产品登记（独立 git）
├── elab-app-common/     # 应用公共层（独立 git）
└── docs/zephyr/         # Zephyr 教程与实机证据
```

## 先确认工作区

```powershell
cd zephyr-workspace
west topdir
west list
```

`west topdir` 应指向本目录；`ZEPHYR_BASE` 是 `zephyr-workspace/zephyr`。旧文档里的 `west\zephyr`、`west\modules` 是历史写法，当前统一用 `zephyr\`、`modules\`。

## 应用目录

| 路径 | 用途 |
|---|---|
| `applications/nrf52/sysmon_bridge/` | nice!nano BLE + USB HID 桥；`sysmon_hid` 当前成品 |
| `applications/nrf52/kharon_probe/` | nRF52840 单板能力探针 |
| `applications/esp32s3/` | ESP32-S3 应用（含配网门户等） |
| `applications/esp32s31/` | Korvo-1 / S31 学习线应用 |
| `applications/stm32f4/` | STM32F411（含 `f411_breath`） |
| `applications/stm32f1/` | STM32F103 迁移练习 |
| `applications/android_monitor/` | Android 近场监控 App |

每个应用自己带 `CMakeLists.txt`、`prj.conf`、`src/`，板级差异放 `boards/*.overlay`；公共能力放 `elab-app-common`，不要复制整块板级到应用里。

## 构建与烧录

```powershell
# 先看 west 是否就绪
west topdir

# nice!nano / nRF52840（示例）
west build -b promicro_nrf52840/nrf52840/uf2 applications/nrf52/sysmon_bridge -d build/sysmon_hid

# ESP32-S3（示例）
west build -b esp32s3_devkitc/esp32s3/procpu applications/esp32s3/s3_wifi_portal -d build/s3_wifi_portal

# STM32F411（示例；实际探针/配置以 19 号文与 kharon-ide 为准）
west build -b <board> applications/stm32f4/f411_breath -d build/f411_breath
```

烧录按板子走：nRF52840 用 UF2 拖放或 `west flash`；ESP32 用 `west flash --esp-device COMx`；STM32 用 DAP-Link/OpenOCD。教程里每条命令都标了对应板子和串口，不要跨板照抄。

## 文档

- 总目录：[`docs/zephyr/README.md`](docs/zephyr/README.md)
- 蓝牙与 USB 主线：[`docs/zephyr/28-Zephyr蓝牙与USB/README.md`](docs/zephyr/28-Zephyr蓝牙与USB/README.md)
- 抓包实战：[`docs/zephyr/28-Zephyr蓝牙与USB/28.6-BLE抓包实战-Wireshark与HCI-Snoop.md`](docs/zephyr/28-Zephyr蓝牙与USB/28.6-BLE抓包实战-Wireshark与HCI-Snoop.md)
- nRF 资源监视器方案：[`docs/zephyr/27-nice-nano-BLE系统资源监视器-可行性与技术方案.md`](docs/zephyr/27-nice-nano-BLE系统资源监视器-可行性与技术方案.md)

## 归档与忽略

- `_archive/nrf52-bringup-20261130/`：2026-11-30 的 bootloader 抓取、烧录状态、网络测试等原始日志，保留备查，不入库。
- `_archive/*.bundle`：旧仓库备份，保留但忽略。
- `.work/`、`.kharon/`、`.vscode/` 本机状态：忽略。
- `build/`、`**/dist/`、`**/.gradle/`、`local.properties`：构建产物，忽略。

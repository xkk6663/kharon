# applications

Kharon 的 freestanding Zephyr 应用按芯片族分层。每个应用自带 `CMakeLists.txt`、`prj.conf`、`src/`，需要板级差异时放 `boards/*.overlay`。

| 芯片族 | 应用 | 用途 |
|---|---|---|
| `nrf52/` | [`sysmon_bridge/`](nrf52/sysmon_bridge/README.md) | nice!nano BLE + USB HID 桥；当前成品 `sysmon_hid` |
| `nrf52/` | [`kharon_probe/`](nrf52/kharon_probe/README.md) | nRF52840 单板能力探针 |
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
| `stm32f4/` | [`f411_rtt/`](stm32f4/f411_rtt/README.md) | 单线 USB：MCUboot serial recovery + CDC console + `dfu` + 1200 bps touch |
| `stm32f1/` | `f103_breath/` | F103 呼吸灯迁移练习 |
| `stm32g4/` | [`ct117e_board_test/`](stm32g4/ct117e_board_test/README.md) | CT117E-M4 板载基础驱动：LCD / 按键 / LED / ADC / 频率捕获 / I2C / SPI NOR / USB CDC |
| `stm32g4/` | [`ct117e_can_node/`](stm32g4/ct117e_can_node/README.md) | 从板测工程复制的 CAN 应用基座；基础驱动保留，CAN 尚未启用 |
| `android_monitor/` | Android App | BLE 近场监控 / HID 手势入口 |
| `app_sim/` | PC 仿真 | Android 前的 MQTT / BLE / 灯光三页仿真 |
| `_template/` | 模板 | 新应用骨架 |

构建命令、板目标和烧录方式见各应用 README 与 [`../docs/zephyr/README.md`](../docs/zephyr/README.md)。公共能力优先走 `elab-app-common`，板级真相走 `kharon-boards`，不要在每个应用里复制整块板级。

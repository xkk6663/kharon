# korvo_apps — Korvo-1 的 RGB 灯效 + 四键 + 功放一体应用

一块 Korvo-1（ESP32-S3）上的整机演示应用：WS2812 灯效引擎、四键输入、功放联动，
状态（模式/基色/亮度/功放）存 NVS，复位后恢复。

| 项 | 值 |
|---|---|
| 硬件 | `esp32s3_korvo/esp32s3/procpu`（板级来自 `kharon-boards`） |
| 主要外设 | WS2812（`LED_STRIP` + `WS2812_STRIP_PULSE_IO`）、ADC、gpio-keys（input 子系统）、功放 |
| 持久化 | NVS（`CONFIG_NVS`，模块 `elab-app-common` 的 `store`） |
| 实测 | **未记录**：灯效帧率、按键响应、功放联动时延都还没有上板数字 |
| 版本 | 0.1.0（`VERSION`），仓 tag `v0.1.0` |

## 构建

```powershell
west build -p always -d build\korvo_apps -b esp32s3_korvo/esp32s3/procpu applications\esp32s31\korvo_apps
```

## 烧录

```powershell
west flash -d build\korvo_apps --esp-device COMx
```

## 依赖与边界

- 依赖本地 `pr-s31` 分支（ESP32-S31 不在上游主干）；换上游 main 编不过不算 bug。
- `CONFIG_INPUT=y` 是必须的：S31 上游板级有 `gpio-keys`，但没开 INPUT 会在链接期报 `input_report` 未定义。
- `CONFIG_LOG_DEFAULT_LEVEL=1`：ADC 每次采样都会打 uncompensated 警告，放开会刷满串口。

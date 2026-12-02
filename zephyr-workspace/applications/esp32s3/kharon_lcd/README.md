# kharon_lcd

ESP32-S3（N16R8）上的 **1.69" 240×280 IPS 触摸屏**工程：ST7789V 显示 + CST816S 触摸 +
**LVGL 9.6** 界面 + 两组 WS2812（IO8 八颗 / IO48 单颗）+ 四个按键；并已叠加
`s3_wifi_portal` 的 Wi-Fi 配网、`portal` 命令与 **MCUboot 双槽 OTA**。

## 硬件接线（2026-11-22 定稿）

屏与触摸在同一个 12 脚模组（KH-2.54FH-1X12P）上：

| 信号 | 引脚 | 说明 |
| --- | --- | --- |
| GND / 3V3 | pin1 / pin2 | 模组供电（**3.3 V**） |
| LCD_SCLK | IO21 | SPI2 SCLK |
| LCD_MOSI | IO47 | SPI2 MOSI |
| LCD_CS | IO10 | 软件 CS（`cs-gpios`） |
| LCD_RST | IO45 | **不接复位**：overlay 里没有 `reset-gpios`，复位走 ST7789 的 `SWRESET`；IO45 是纯按键（切 IO48） |
| LCD_DC | IO17 | 命令/数据 |
| LCD_BL | IO18 | 背光，高电平有效 |
| TP_SCL / TP_SDA | IO42 / IO41 | I2C0，CST816S @0x15 |
| TP_RST / TP_INT | 未接 | 驱动走轮询采样（100 ms） |

灯与按键：

| 信号 | 引脚 | 逻辑 |
| --- | --- | --- |
| WS2812 ×8 | IO8 | RMT 通道 1；上电全亮；**IO14 切换亮/灭**、**IO19 降一档、IO20 升一档**（8 档，仅 `KEYS=y`） |
| WS2812 ×1 | IO48 | RMT 通道 0（板载灯，`zephyr,led-strip`）；**IO45 切换开/关**，状态色按链路呼吸 |

## 设备树要点

- `kh_dbi: mipi_dbi`（`zephyr,mipi-dbi-spi`）挂 `spi2`，4 线 SPI，20 MHz，`write-only`，
  **没有 `reset-gpios`**（IO45 当作按键用，面板复位靠 `SWRESET` 命令）。
- `lcd: st7789v@0`：240×280，`x-offset=0` / `y-offset=20`（显存 240×320 居中裁切），
  `mdac=0xC0`（MY|MX，等价于已验证的 ESP-IDF 例程 `esp_lcd_panel_mirror(true, true)`），
  反色走驱动默认的 `inversion_on`（INVON）。
- `cst816s@15` 在 `i2c0`；`chosen { zephyr,touch = &cst816s; }` 让 LVGL 自动建指针输入。
- 板级 `buttons`（原 IO45 按键）在 overlay 里 `status = "disabled"`，按键统一由 app 轮询。

## 升级体系（16 MB Flash + MCUboot + 公网 OTA）

本工程已从 simple-boot 切到 **sysbuild + MCUboot 双槽**，并跑通局域网 `/ota` 与公网 HTTPS 拉取：

| 项 | 现状 |
| --- | --- |
| Flash | 16 MB：`mcuboot 64K / sys 64K / slot0 6M / slot1 6M / NVS 1M / assets 2880K / coredump 64K` |
| 换槽 | `SWAP_USING_MOVE`；应用只写非运行槽，重启由 bootloader 按 trailer 决定 |
| 签名 | RSA-2048；自动签名版本是 `0.0.0`，发版必须用 `imgtool sign --version 0.0.NNN` 重签 |
| 自证 | `PERMANENT` + 应用侧 60 s 窗口（版本 / 崩溃计数 / 上次干净退出 / 链路）；**常量未同步时窗口会空转**，见文档 2.8 |
| 公网 | pull 模式，`120.76.230.17:8443`；TLS 1.2 + 镜像签名 + OFFER HMAC + token/nonce |
| 实测 | 云 v165：68.7 s、约 19 KB/s；局域网 v164：31 s、约 43 KB/s；v169 换槽中 5 次复位仍成功 |

完整分析（16 MB 分区逐段账、槽尾 64 B trailer 实测、MOVE 状态机、公网端点/六道门禁/四道锁）：

- [`docs/ota-upgrade-system-analysis.md`](docs/ota-upgrade-system-analysis.md)
- 配图在 [`docs/assets/`](docs/assets)：`upgrade-flash-map.svg`、`upgrade-mcuboot-swap.svg`、`upgrade-cloud-ota.svg`、`upgrade-security-layers.svg`

## 构建

本工程必须走 **sysbuild**（否则不会编 mcuboot）。仓库已有封装脚本，推荐直接跑：

```powershell
Set-Location '<repo-root>\zephyr-workspace'
pwsh .work/kharon_build.ps1 -Variant g4 -Pristine
```

脚本会设置 `ZEPHYR_BASE`、`ZEPHYR_SDK_INSTALL_DIR`、`EXTRA_ZEPHYR_MODULES`，并执行：

```powershell
west build --sysbuild -b esp32s3_korvo/esp32s3/procpu `
  -d build/esp32s3/kharon_lcd/g4 `
  applications/esp32s3/kharon_lcd
```

产物分 app / mcuboot 两套：`g4/kharon_lcd/zephyr/zephyr.signed.bin` 与 `g4/mcuboot/zephyr/zephyr.bin`。
换 `-Variant` 就是换 build 目录；`-Pristine` 等价 `-p always`。

烧录（USB-Serial-JTAG）：

```powershell
west flash -d build/esp32s3/kharon_lcd/g4 -- --esp-device COM11
```

## 变体

变体只是 build 目录与 `EXTRA_CONF_FILE` 的组合；当前 OTA 验收使用 `g4`，
`default` / `nokeys` 保留作屏、触摸、按键的 bring-up。

| 变体 | build 目录 | 说明 |
| --- | --- | --- |
| `default` | `build/esp32s3/kharon_lcd/default` | 四个按键生效，适合屏/灯 bring-up |
| `nokeys` | `build/esp32s3/kharon_lcd/nokeys` | `EXTRA_CONF_FILE=nokeys.conf`，不碰 IO19/IO20，USB 控制台常驻，适合 bring-up |

```powershell
west build --sysbuild -b esp32s3_korvo/esp32s3/procpu `
  -d build/esp32s3/kharon_lcd/nokeys applications/esp32s3/kharon_lcd `
  -- -DEXTRA_CONF_FILE=<app 目录>\nokeys.conf
```

## 同步呼吸（breath_sync）

IO48 单颗灯不是简单亮/灭，而是走 `src/breath_sync.c` 的**绝对时间呼吸**：

- 亮度 = `LUT[phase(utc_us)]`，每帧从 UTC 重算，不留累加状态；
- 本工程暂无授时通道，`breath_clock_init_freerun()` 自由运行 → 一致性等级 0，
  `breath_gain_guard()` 把亮度砍半（"没对上表"的视觉提示，规范要求）；
- 之后接入 SNTP / 相位脉冲，只需调 `breath_clock_observe_src()`，呼吸规则一行不用改；
- 启动时跑 `breath_selftest()`（LUT 校验和必须 `0x51521FF6`），日志可见；
- IO45 按键 = 开关这路呼吸（关掉时写全 0，不再刷帧）。

## 上电自检（不需要看屏也能判断链路）

串口日志按顺序给出：

```
backlight IO18 on
panel 240 x 280, driver st7789v@0, blanking_off rc=0
panel white fill rc=0            ← SPI/MIPI-DBI/ST7789V 写入链路
strip8 applied: 8 pixels, rc=0   ← RMT 通道 1 + IO8
touch probe OK: cst816s chip id = 0xb5   ← 模组 3V3/GND 与 I2C(IO42/IO41)
breath_sync ok: lut 0x51521ff6, period 4000000 us
strip48 breath first frame, rc=0 ← RMT 通道 0 + IO48
LVGL ui built (LV_VERSION 9.5.0)
```

（上面这段是 2026-11-22 抓的串口日志，当时还是手放的 9.5.0；lvgl 换成 manifest 钉的
9.6.0 之后，这一行会打印 `LV_VERSION 9.6.0`。）

之后每 30 s 一条心跳：`hb t=..s frames=.. 8x=1/8 rgb48=1 s8rc=0 s48rc=0 touch=1`。

## 诊断命令（`portal` shell，也可走 `GET /api/shell?k=<口令>&cmd=`）

| 命令 | 作用 |
| --- | --- |
| `portal status` | 链路状态快照 |
| `portal drop` | 模拟**用户主动**断开（`reason=2`，运行期重连被抑制，不会自己连回） |
| `portal drop hard` | 模拟**意外掉线**（不打用户标记）→ 触发 `runtime reconnect n/10` 退避重连 |
| `portal led on\|off\|toggle` | 切 IO48（等同按 IO45） |
| `portal ocheck` / `portal ostat` | 强制跑一轮云 OTA 检查 / 打印云通道快照 |
| `portal otoken <hex>` | 写云设备 token 进 NVS（不回显） |

复位原因 `rst` / `rstc` 现已完整映射（此前 `#ifdef ESP_RST_USB` 对枚举永远为假，
11/12/13/14/15 都会被显示成 `other`）：刷机复位现在显示 `rst=usb rstc=11`。

## 已知取舍

1. **IO19/IO20 与原生 USB 冲突**：这两根是 ESP32-S3 的 USB D-/D+，而 console 走
   `usb_serial`。所以只有 `KEYS=y` 变体才接管这两个脚（亮度 -/+），接管后 USB 控制台必然掉线；
   **IO45（切 IO48）与 IO14（切 IO8 八颗灯）与 USB 无关，任何变体下都常驻可用**。
2. **IO45 已不再兼作 LCD_RST**：overlay 里的 `mipi_dbi` 没有 `reset-gpios`，面板复位靠
   ST7789 的 `SWRESET` 命令，因此按 IO45 只切灯、不会复位或黑屏，松开也不重放初始化。
   历史版本（IO45 当 RST）那套"按下硬复位、松手 `panel_reinit()`"的逻辑已删除。
3. **背光未出光（硬件遗留）**：本模组的 BL 脚（pin8 → IO18）不随高电平点亮，直接把 IO18
   接到 3V3 也不亮，已排除 GPIO 极性/走线；触摸芯片能应答，说明模组供电正常。
   软件侧只按正常语义把 IO18 拉到高电平，待确认该模组真实 BL 脚位或更换模组后即可出图。
4. **flash 容量**：芯片是 N16R8（16 MB），板级 `*_defconfig` 已开
   `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`，并使用自定义 16 MB 分区表。
   "板级 dts 仍写 8 MB、启动提示 detected 16384k larger than 8192k"是合并前的历史状态，已不再适用。
5. **LVGL 源码来源（2026-11-26 已归位）**：`modules/lib/gui/lvgl` 现在是 west manifest
   钉住的版本——**LVGL 9.6.0**（`c9ffd469`，`github.com/zephyrproject-rtos/lvgl`，
   2026-10-02）。此前那份手放的 LVGL 9.5.0（从 ESP-IDF managed_components 拷来、无 `.git`）
   已整体归档到 `zephyr-workspace\.work\lvgl-local-9.5\`，需要回退时直接换回即可。
   该仓是浅克隆（`--depth 1`，只含钉住的那一个 commit），日后执行 `west update lvgl`
   会补齐分支与历史；版本号见 `include/lvgl/lv_version.h`。

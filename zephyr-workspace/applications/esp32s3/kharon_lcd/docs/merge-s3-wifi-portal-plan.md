# kharon_lcd 叠加 s3_wifi_portal：技术方案与决策报告（v1）

- 日期：2026-11-22
- 目标宿主：`applications/esp32s3/kharon_lcd`（ESP32-S3 **N16R8**：16 MB flash + 8 MB octal PSRAM）
- 功能来源：`applications/esp32s3/s3_wifi_portal`（Wi-Fi STA+AP 配网门户、HTTP/OTA、LED 状态、云接口）
- 本报告状态：**只调研与决策，不改代码**。所有"改哪一行"都写成待执行清单，等确认后再动手。
- 证据口径：`[源码]`＝已逐行核对；`[实测]`＝仓库内构建/验收日志；`[推导]`＝按源码公式算出的值；`[估]`＝量级估算，需 Gate 实测收敛。

---

## 0. 结论摘要

**合并可行，但不是"复制粘贴"。** 源码层面几乎没有互斥（同名符号只有 `breath_sync` 一份重复副本、`main()` 只能留一个），真正的墙只有三处，另加一个构建事实：

| # | 约束 | 事实 | 结论 |
|---|---|---|---|
| 1 | **Flash 槽位** | 两工程现用 4 MB 表（slot 1344 KB ×2）；portal 自述槽上限 1280 KB，镜像已 761,620 B `[实测]`，kharon 542,996 B `[实测]`，合并估 1.15–1.35 MB `[估]` | 必须换 16 MB 自定义布局，**6 MB × 2** |
| 2 | **内部 SRAM** | ESP32-S3 的 IRAM/DRAM 是同一片 512 KB SRAM 的两种总线视图；当前 pool 415,492 B，kharon 已用 220,696 B `[实测]`；portal 自身接近上限（`prj.conf:162-166` 记录曾溢出 22 KB） | **LVGL 渲染缓冲 + LVGL 堆必须搬 PSRAM**，不是"优化项"而是"能不能起来"的前提 |
| 3 | **外设所有权** | IO48 只有一颗 WS2812，两工程各有一套 40 ms 写帧；IO45 = LCD_RST 且与 KEY 复用；IO19/IO20 = 原生 USB D-/D+ | IO48 归 `led_status` 单 owner；IO45 由 kharon 独占轮询；合并默认 `KHARON_LCD_KEYS=n` |
| 4 | **构建事实** | 当前 kharon_lcd 是 **simple-boot（无 mcuboot）**，镜像烧在 0x0；portal 是 sysbuild+mcuboot+swap-move | 合并必须切 sysbuild+mcuboot，**首次整片重烧**，NVS 搬家 → Wi-Fi 凭据需重新配网 |

还有四个必须一起做的"硬前提"：

1. 板级 dts 的 `flash0` 从 8 MB 改 **16 MB**，分区表改成 16 MB 自定义表（**必须放板级，不能放 app overlay**，否则 mcuboot 看不到同一张表）。
2. 板级 defconfig 补 `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`（现在全树默认 2 MB，这是一处**既有缺陷**）。
3. `&psram0 { size = <0x800000>; }` + `CONFIG_ESP_SPIRAM=y` + `SPIRAM_MODE_OCT=y`。
4. `CONFIG_LV_Z_VDB_CUSTOM_SECTION=y` + `CONFIG_LV_Z_MEMORY_POOL_CUSTOM_SECTION=y`（本树 linker 已内置 `.lvgl_buf` / `.lvgl_heap` 落点，**不需要自己写 linker 脚本**）。

**工具链更正**：`<zephyr-sdk>\gnu\xtensa-espressif_esp32s3_zephyr-elf\bin\...-gcc.exe` 实际存在，版本 14.3.0 `[实测]`。之前"SDK 没有 xtensa 工具链"的判断是错的（它在 `gnu/` 子目录，不在 SDK 顶层）。因此 Gate 0 可以本机跑通；但按既有偏好，编译/烧录仍由你执行（或你确认后我再跑）。

---

## 1. 目标与边界

### 1.1 要"叠"过来的能力（portal 全量）

- APSTA 共存：SoftAP `S3-Portal` / `192.168.4.1` + STA 自动重连（`portal_cfg.h`）
- Captive Portal：DHCP option 114 + UDP:53 DNS 劫持 + `/*` 302
- HTTP server：配网页 `/`、`/api/status`、`/api/wifi|saved|scan`、`/api/shell`、`/api/ota/*`、`/api/drops`、`/api/boot`
- mDNS：`s3portal.local`
- OTA：本地推送（HTTP :8080，PSK+HMAC）+ 公网拉取（TLS/mbedTLS，内嵌 CA）
- 状态灯：IO48 单颗 WS2812 呼吸（红/蓝/绿/紫），相位来自绝对 UTC（`breath_sync`）
- SNTP 对时 + HTTP 出网自检 + 掉线账本 + 栈水位

### 1.2 kharon_lcd 保留

- ST7789V 240×280（SPI2 40 MHz，4 线，无 reset-gpios）+ CST816S 触摸 + LVGL 9.5 UI
- IO8 八颗 WS2812（RMT ch1）+ 亮度/开关
- IO45 复用处理：按下 = 面板硬复位 → 松开补 `panel_reinit()` + 全屏重绘
- 上电自检日志、心跳

### 1.3 明确删除（合并时）

- kharon `main.c` 里整套 IO48 逻辑：`pixels48`、`breath_base`、`breath_clk`、`strip48_breath_frame()`、`strip48_off()`、`rgb48_toggle()`、40 ms 呼吸调度（`src/main.c:69-171, 574-616`）
- kharon `main.c` 的 15 ms 永久主循环（改成：主线程只做编排，按键/心跳落一个 2 KB 小线程）
- `src/breath_sync.c` / `src/breath_sync.h` 本地副本（与 module 版本 **SHA256 完全相同** `[实测]`：`C3DAA096…DCD4F3C`）

### 1.4 明确不动

- 背光 BL(IO18) 不出光：已排除 GPIO/极性/走线，属模组硬件遗留（`README.md:105-107`），本次合并不处理
- ST7789 的 `mdac=0xC0`、`y-offset=20`、`vcom/gctrl/gamma` 等已跑通参数
- IO8 灯串配色与 8 档亮度

---

## 2. 现状事实（合并前基线）

### 2.1 kharon_lcd

| 项 | 值 | 来源 |
|---|---|---|
| 镜像 | 542,996 B / 8,388,352 B (6.47%) | `.work/lcd-build3.log:322` `[实测]` |
| IRAM 段 | 57,576 B / 415,492 B (13.86%) | 同上 `:323` |
| DRAM 段 | 163,120 B / 399,108 B (40.87%) | 同上 `:324` |
| boot 方式 | **simple-boot（无 mcuboot）** | FLASH 段长度 = 8 MB − 0x100，正是 `soc/espressif/esp32s3/default.ld:87-91` 的非 mcuboot 分支；mcuboot 分支为 8 MB − 0x80 且另有 0x20 镜像头 `[推导]` |
| 分区表 | `partitions_0x0_amp.dtsi` → 实际是 **4 MB** 表 | `kharon-boards/.../esp32s3_korvo_procpu.dts:13` → `partitions_0x0_amp_4M.dtsi` `[源码]` |
| flash DT | 8 MB | 同上 `:61-64`（README 已记录启动日志提示"检测 16384k > 配置 8192k"） |
| FLASHSIZE Kconfig | **未设置 → 全树默认 2 MB** | `soc/espressif/common/Kconfig.esptool:152-171` `[源码]`（既有缺陷） |

### 2.2 s3_wifi_portal

| 项 | 值 | 来源 |
|---|---|---|
| 镜像 | 761,620 B（2026-11-14 烧录并 Hash verified） | `ACCEPTANCE.md:3,10` `[实测]` |
| 构建 | `--sysbuild` + `SB_CONFIG_BOOTLOADER_MCUBOOT=y` + **SWAP_USING_MOVE** | `sysbuild.conf:15,38-39` `[源码]` |
| 分区 | 4 MB 表：slot0 0x20000+1344K / slot1 0x170000+1344K / storage 0x3B0000+192K | `partitions_0x0_amp_4M.dtsi` `[源码]` |
| OTA 硬编码 | `OTA_SLOT_MAX_BYTES (1344*1024 - 64*1024)`；`RB_MAXSEG 6` | `src/l0/ota.h:44`、`src/l0/ota.c:111` `[源码]` |
| 页面吞吐基线 | 页面 4118 B / 200.8 ms ≈ **177 kbit/s** | `ACCEPTANCE.md:15` `[实测]` |

### 2.3 构建注入（决定 breath_sync 怎么处理）

- `kharon-ide/providers/official/zephyr/west/provider.yaml:77`：`EXTRA_ZEPHYR_MODULES: "${zephyr_root}/kharon-boards;${zephyr_root}/elab-app-common"` `[源码]`
- `elab-app-common/zephyr/module.yml` → `build: cmake: .`；其 `CMakeLists.txt` 固定编 `breath_sync.c` / `ota_engine.c`，`NVS=y` 时加 `store.c` `[源码]`
- portal 的 `ota.c` / `ota_cloud.c` **已经 `#include "ota_engine.h"`** `[源码]`，即它本来就依赖 `elab-app-common` module
- **风险点**：sysbuild 不会把 app 的 CMake 变量自动传给 mcuboot 子构建（`share/sysbuild` 里没有对 `EXTRA_ZEPHYR_MODULES` 的转发 `[源码]`）。而 mcuboot 也要识别 `esp32s3_korvo` 这块**module 里的板**。→ 构建脚本必须用**环境变量** `ZEPHYR_EXTRA_MODULES`（子构建继承环境），不要只依赖 IDE provider 传的 CMake 变量。

---

## 3. Flash / 分区规划（正面回答"16 MB 怎么做双分区"）

### 3.1 为什么现在不能用

现表（`partitions_0x0_amp_4M.dtsi` `[源码]`）：

| 分区 | 偏移 | 大小 |
|---|---|---|
| mcuboot | 0x000000 | 64 KB |
| sys | 0x010000 | 64 KB |
| image-0 | 0x020000 | 1344 KB |
| image-1 | 0x170000 | 1344 KB |
| image-0-appcpu | 0x2C0000 | 448 KB（S3 单核，无用） |
| image-1-appcpu | 0x330000 | 448 KB（无用） |
| image-0/1-lpcore | 0x3A0000 / 0x3A8000 | 32 KB ×2（无用） |
| storage | 0x3B0000 | 192 KB |
| coredump | 0x3FF000 | 4 KB |

合并镜像估 1.15–1.35 MB `[估]`，距 1344 KB 只剩 <100 KB；portal 自己的注释也写着"槽上限 1280 KB，当前镜像 853 KB"（`prj.conf:237`，注意那是旧镜像的口径，实测已是 761,620 B）。**没有余量，必须换表。**

### 3.2 候选与决策

| 候选 | 布局 | 评价 |
|---|---|---|
| A 官方 `partitions_0x0_default_16M.dtsi` | slot 7936 KB ×2，lpcore 32 KB ×2，storage 192 KB，coredump 4 KB，**0xFE0000–0xFFF000 有 124 KB 空洞** | 上游维护、风险最低；但带两个 S3 用不上的 lpcore 分区，且尾部有洞 |
| B（**推荐**） | slot **6144 KB ×2** + storage 256 KB + assets 3648 KB + coredump 64 KB，**刚好铺满 16 MB，无空洞** | 槽占 21%，槽尾 trailer 20 KB；assets 可留给 LVGL 图片/页面/字体 |
| C 官方 `partitions_0x0_amp_16M.dtsi` | 5952 KB ×2 + appcpu 1984 KB ×2 + lpcore + 192 KB + 4 KB | **不要用**：appcpu 分区在单核 S3 上纯浪费 3.9 MB |

**决策：B。** 若你更信任上游表，A 也能跑，只需把 `build`/签名脚本里的 slot 值改成 8,126,464。

### 3.3 推荐布局（可直接抄成 dtsi）

| 分区 | label | 偏移 | 大小 | 说明 |
|---|---|---|---|---|
| boot | `mcuboot` | `0x000000` | 64 KB (`0x10000`) | mcuboot 本体 |
| sys | `sys` | `0x010000` | 64 KB | 保留（兼容上游表结构，当前不挂镜像） |
| slot0 | `image-0` | `0x020000` | **6144 KB (`0x600000`)** | 运行槽 |
| slot1 | `image-1` | `0x620000` | **6144 KB** | OTA 落盘槽 |
| storage | `storage` | `0xC20000` | 256 KB (`0x40000`) | NVS / settings / Wi-Fi 凭据 |
| assets | `assets` | `0xC60000` | 3648 KB (`0x390000`) | 预留（未挂 fs），给图片/字体/页面 |
| coredump | `coredump` | `0xFF0000` | 64 KB | 崩溃转储（当前 `CONFIG_COREDUMP=n`） |

校验：`0x20000 + 0x600000*2 + 0x40000 + 0x390000 + 0x10000 = 0x1000000` `[推导]`。
所有偏移均为 4 KB 对齐（flash `erase-block-size=4096`、`write-block-size=4`，见 `esp32s3_common.dtsi:235-238` `[源码]`）。

### 3.4 槽里到底能放多少（trailer 计算）

MOVE 模式的槽尾状态表公式（`bootloader/mcuboot/boot/zephyr/CMakeLists.txt:763-793` `[源码]`）：

```
trailer = key_size(RSA-2048≈256) + magic(≈16) + max_align*4(=16) + sectors*(3*write_size)
        = 256 + 16 + 16 + 1536*(3*4) = 18,720  →  按 4 KB 对齐 = 20,480 B
```

- 6 MB 槽：1536 个 4 KB 扇区 → trailer **20 KB**，可用 **6,270,976 B** `[推导]`
- 对比 1344 KB 槽：336 扇区 → trailer 8 KB（portal 现在的口径）

**注意：链接器不会帮你挡住超槽。** xtensa/esp32 的 `default.ld` 用 `FLASH_SIZE`（16 MB）做 `FLASH` 段，不使用 `CONFIG_FLASH_LOAD_SIZE`（全树 grep 只有 ARM/RISC-V 等 linker 用到它 `[源码]`）。真正的闸门是 POST_BUILD 的 `imgtool sign --slot-size`：`image.py:467-476` 的 `check_trailer()` 在 `payload + trailer > slot_size` 时直接 `UsageError` `[源码]`。**不要关掉签名**，否则这层保护就没了。

### 3.5 连带改动清单（缺一不可）

| # | 改动 | 位置 | 为什么 |
|---|---|---|---|
| F1 | 新增 `partitions_16m.dtsi`（上表），并把板级 dts 的 `#include <espressif/partitions_0x0_amp.dtsi>` 换成它 | `kharon-boards/boards/espressif/esp32s3_korvo/` | **mcuboot 与 app 必须看到同一张表**；app overlay 不会传给 mcuboot 子构建 `[源码]` |
| F2 | `&flash0 { reg = <0x0 0x1000000>; ranges = <0x0 0x0 0x1000000>; }` | 板级 dts:61 | 否则 DT 仍按 8 MB 解释，`FLASH_SIZE` 也不对 |
| F3 | `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` | 板级 `*_defconfig` | 默认是 2 MB（`Kconfig.esptool:154`），当前工程实际就是 2 MB 头 `[源码]`；顺带消掉 README 里那条"检测 16 MB > 配置 8 MB"警告 |
| F4 | `CONFIG_ESPTOOLPY_OCT_FLASH` **保持关闭** | — | N16R8 = quad flash + octal PSRAM，两者线模式独立（`Kconfig.esptool:6-14` 明确写了） `[源码]` |
| F5 | 新 `sysbuild.conf`（app 目录）：`SB_CONFIG_BOOTLOADER_MCUBOOT=y` + `SB_CONFIG_MCUBOOT_MODE_SWAP_USING_MOVE=y` + `OFFSET=n` | 参照 portal `sysbuild.conf:15,38-39` | 现表无 scratch，只能 MOVE/OFFSET；MOVE 才有"旧槽可回滚"这条路（portal 的实测结论） |
| F6 | `CONFIG_BOOTLOADER_MCUBOOT=y`（app 侧） | prj.conf | 让 app 走 slot0、生成 mcuboot 头 |
| F7 | `imgtool --slot-size` 改 **6,291,456**（若还保留手工重签脚本） | 见 §9.4 | Zephyr 自己签名时是从 `slot1_partition` 的 `reg` 自动取的（`cmake/mcuboot.cmake:89-107` `[源码]`），手工脚本必须跟 DT 对齐 |
| F8 | 首次烧录必须**整片擦除**并同时烧 mcuboot + app | 见 §9.3 | 旧固件是 simple-boot 在 0x0，新固件在 0x20000；不擦会出现"旧镜像残留在槽里" |
| F9 | 接受 **NVS 搬家**（0x3B0000 → 0xC20000）→ 已存 Wi-Fi 凭据失效，需重新配网 | — | NVS 偏移变了，`settings` 找不到旧命名空间 |
| F10 | `sys` 分区保留 64 KB | — | 当前不用，但保留与上游表同构，后续要放 factory/元数据时不用再动表 |

---

## 4. PSRAM（8 MB octal）

### 4.1 为什么是"必须"

见 §5 的 SRAM 预算：合并后内部 SRAM 只剩几十 KB 余量，而 LVGL 自己就占 **59,648 B**（VDB 26,880 B + 堆 32,768 B）。把这两块搬进 PSRAM，是把"能不能跑"变成"能跑"的最短路径，且**不需要改 linker**。

### 4.2 配置

设备树（app overlay）：

```dts
&psram0 {
    size = <0x800000>;   /* 8 MB。默认是 0，Kconfig 靠这个值推导 ESP_SPIRAM_SIZE */
};
```

Kconfig：

```
CONFIG_ESP_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y          # N16R8 的 PSRAM 是 octal；flash 仍是 quad
CONFIG_SPIRAM_SPEED_80M=y         # 依赖 FLASHFREQ_80M；S3 默认就是 80m
CONFIG_ESP_SPIRAM_MEMTEST=y       # Gate 0 打开，验收后改 n（省 ~1 s 启动）
CONFIG_LV_Z_VDB_CUSTOM_SECTION=y
CONFIG_LV_Z_MEMORY_POOL_CUSTOM_SECTION=y
CONFIG_LV_Z_VDB_ALIGN=64          # PSRAM cache line 友好；默认 4
```

### 4.3 落点证据链（为什么不用自己写 linker）

1. `soc/espressif/common/Kconfig.spiram:74-77`：`ESP_SPIRAM_SIZE` 默认取 `psram0` 的 `size`；为 8 MB 时 `SPIRAM_TYPE` 自动选 `ESPPSRAM64` `[源码]`
2. `soc/espressif/esp32s3/default.ld:1153-1196`：`.ext_ram.data (NOLOAD)` 里 `KEEP(*(.lvgl_buf*))`、`KEEP(*(.lvgl_heap*))`，还有 `.mbedtls_heap`、`.ot_msg_pool`；`CONFIG_ESP32_WIFI_NET_ALLOC_SPIRAM` 时 Wi-Fi/net 的 `.noinit` 也进这里 `[源码]`
3. `modules/lvgl/lvgl.c:107-128`：`CONFIG_LV_Z_VDB_CUSTOM_SECTION` → `Z_GENERIC_SECTION(.lvgl_buf) __aligned(CONFIG_LV_Z_VDB_ALIGN)` `[源码]`
4. `modules/lvgl/lvgl_mem.c:17-24`：`CONFIG_LV_Z_MEMORY_POOL_CUSTOM_SECTION` → `HEAP_MEM_ATTRIBUTES = Z_GENERIC_SECTION(.lvgl_heap) __aligned(8)` `[源码]`
5. `default.ld:1253`：`ASSERT((_ext_ram_end - _ext_ram_start) <= CONFIG_ESP_SPIRAM_SIZE)`，编译期就会挡住"放不下" `[源码]`

**结论：只要 4 个开关 + DT size，LVGL 缓冲和堆自动进 PSRAM。**

### 4.4 刷屏路径：PSRAM 里的缓冲能不能被 SPI 送出去

能。两条证据：

- `dts/xtensa/espressif/esp32s3/esp32s3_common.dtsi:430-438`：`spi2` 只有 `dma-host = <0>`，**没有 `dma-enabled`**；kharon 的 overlay 也没加，所以 `cfg->dma_enabled = false` `[源码]`
- `drivers/spi/spi_esp32_spim.c:352,380`：`prepare_data = !cfg->dma_enabled`，PIO 路径由 HAL 把数据从 buffer 搬进 SPI FIFO 寄存器——**CPU 读 PSRAM 完全没问题** `[源码]`
- 反过来，如果哪天为了提速给 spi2 加 `dma-enabled`，`spi_esp32_spim.c:229-236` 会对"非 DMA-capable 的 tx buffer"做 `k_malloc + memcpy` 中转 `[源码]`。也就是说 **PSRAM 缓冲 + DMA 也能跑，只是每块多一次 19 KB 的 memcpy**。

帧率估算（6 MHz? 不，SPI 40 MHz）：一屏 240×280×2 = 134,400 B ≈ 26.9 ms 纯传输；20% 局部刷新一块 26,880 B ≈ 5.4 ms。PIO 每 64 B 一次 FIFO 填充还会加一点开销 `[估]`，Gate 3 用实际帧率收敛。

### 4.5 PSRAM 的四个坑（必须写进验收）

| 坑 | 证据 | 对策 |
|---|---|---|
| **初始化失败是静默的** | `soc/espressif/common/esp_psram.c:81-102`：`esp_psram_chip_init()` / `esp_psram_init()` 失败只 `ets_printf("Failed to Initialize external RAM, aborting.")` 然后 `return`，**不 panic** `[源码]` | `main()` 开头 `#include <esp_psram.h>` + `__ASSERT(esp_psram_is_initialized(), ...)`（声明在 `modules/hal/espressif/components/esp_psram/include/esp_psram.h:36,43`；若头不可见，退化为启动日志打印 `esp_psram_get_size()` 并人工核对 8 MB） |
| **flash 擦写期间 PSRAM 不可访问** | 二者共用 MSPI，写 flash 会关 cache；LVGL 若在窗口内跑会碰 PSRAM | ① OTA/TLS 栈**绝不搬 PSRAM**；② ISR 不碰 PSRAM；③ 若 Gate 4 出现 cache error，在 OTA 写入窗口用 LVGL mutex 暂停 `lv_timer_handler` |
| **`.ext_ram` 是 NOLOAD** | `default.ld:1153` | 启动时 `esp_psram.c:133-134` 已对 `_ext_ram_bss_start..end` 做 memset，LVGL 区会被清零，安全 `[源码]` |
| **MCUboot 构建默认关 PSRAM** | `Kconfig.spiram:9-12`：`default n if MCUBOOT` `[源码]` | 这是"官方未验证组合"的信号 → Gate 0 先做最小冒烟；mcuboot 自己不需要 PSRAM，app 显式 `=y` 即可 |

### 4.6 二级杠杆（Gate 1 余量不够时再用）

| 杠杆 | 配置 | 省多少 DRAM | 风险 |
|---|---|---|---|
| Wi-Fi 堆搬 PSRAM | `CONFIG_ESP_WIFI_HEAP_SPIRAM=y`（`drivers/wifi/esp32/Kconfig.esp32:39-49`） | 系统堆需求量 51,200 → 25,400，**少 25.8 KB** `[源码]` | 驱动堆在 PSRAM；flash 写窗口风险同上，需 Gate 2 压测 |
| Wi-Fi/net 池搬 PSRAM | `CONFIG_ESP32_WIFI_NET_ALLOC_SPIRAM=y`（`:80-85`） | 静态 RX 缓冲 10×1.6 KB + net `.noinit` ≈ **12–20 KB** | 用 177 kbit/s 页面基线复测吞吐 |
| HTTP 客户端 4→2 | `CONFIG_HTTP_SERVER_MAX_CLIENTS=2` | 2×6144 = **12.3 KB** 栈 | 多手机同时配网会排队；配网场景 2 个够 |
| `panel_band` 40→8 行 | `main.c:307-308` | **15.4 KB** | 白屏自检多 28 次 `display_write`，启动多几毫秒 |

---

## 5. 内部 SRAM（真正的硬墙）

### 5.1 正确口径（不要看百分比）

ESP32-S3 的 `iram0_0_seg` 与 `dram0_0_seg` 是**同一片 SRAM 的不同总线地址**：

- `soc/espressif/esp32s3/default.ld:669-676`：`.dram0.dummy` 把 DRAM 起点推到 IRAM 尾部，注释写明 "iram0_0_seg and dram0_0_seg reflect the same address space on different buses" `[源码]`
- 所以 `iram 13.86%` 与 `dram 40.87%` **不能分开看**，真实口径是 **iram_used + dram_limit**。

当前（simple-boot）：

```
pool   = 57,576 (iram 已用) + 399,108 (dram 剩余上限) = 456,684 B ≈ 446 KB
已用   = 57,576 + 163,120 = 220,696 B（占 pool 48.3%）
余量   = 194,796 B ≈ 190 KB
```

（`memory.h:124-131`：simple-boot 下 `USER_DRAM_END = DRAM_SHARED_BUFFERS_END = 0x3FCE9704`，`SRAM1_DRAM_START = 0x3FC88000`，两者之差正好 399,108 `[推导]`）

切到 mcuboot 后，顶部要给 bootloader 的 `iram_loader/dram_loader/iram_seg` 让位（`memory.h:57-89` `[源码]`）：

```
USER_DRAM_END = BOOTLOADER_DRAM_LOADER_SEG_START = 0x3FCE4F00
pool   = 397,056 B（比 simple-boot 少 18,436 B ≈ 18 KB）
余量   = 397,056 - 220,696 = 176,360 B ≈ 172 KB
```

**记住这个数：397,056 B。合并后的所有新增静态占用都要从这里扣。**

### 5.2 合并静态占用表（portal + LVGL + kharon）

| 项 | 量 | 依据 | 能否进 PSRAM |
|---|---|---|---|
| 系统堆 `HEAP_MEM_POOL_SIZE=49152` | 48.0 KB | portal `prj.conf:165` | 否（堆元数据/分配策略在内 RAM；可缩，不可搬） |
| Wi-Fi 堆附加 `HEAP_MEM_POOL_ADD_SIZE_ESP_WIFI` | 51.2 KB | `Kconfig.esp32:29-37` | **是**（杠杆 1） |
| 显式线程栈合计 | **117,072 B ≈ 114 KB** | 见 5.3 | 否（Xtensa 中断跑在当前栈上，绝不能进 PSRAM） |
| Wi-Fi/WPA/mDNS 驱动线程栈 | ~12 KB `[估]` | 驱动内部 | 否 |
| net 静态池 | ~12 KB | `net_pkt.c:145-151`：32×128B ×2 + pkt 16×~112 ×2 | **是**（杠杆 2，部分） |
| Wi-Fi 驱动 + TLS/PSA 静态 .bss | 40–70 KB `[估]` | `MBEDTLS_PSA_KEY_SLOT_COUNT=4`、ESP Wi-Fi blob | 否 |
| 内核对象/日志缓冲/shell | ~10 KB `[估]` | — | 部分 |
| LVGL VDB 20% | 26,880 B | 240×280×2×20% | **是（必搬）** |
| LVGL 堆 | 32,768 B | `LV_Z_MEM_POOL_SIZE=32768` | **是（必搬）** |
| `panel_band` 240×40×2 | 19,200 B | `main.c:307-308` | 可缩到 8 行 = 3,840 B |

**结论**：裸合并大约落在 **320–350 KB / 397 KB** 区间 `[估]`；减去 LVGL 59,648 B + `panel_band` 15,360 B 后可回到 **245–276 KB**，余量 **120–150 KB**。这才有资格谈"稳定运行"。

> 保守校验：portal 在 mcuboot 布局下的 DRAM 上限只有 380,672 B，而它 `prj.conf:162-166` 明确记录"TLS 进来后 DRAM 曾溢出约 22 KB，靠 `HEAP 64K→48K` + `PSA 16→4` 腾出约 26 KB 才过"。也就是说 **portal 自己已经贴着上限**，合并时任何"应该够吧"的假设都会在 Gate 1 立刻被打脸。上表的意义是：先算清哪些能搬，再谈编译。

### 5.3 显式线程栈清单（源码逐个统计，`[源码]`）

| 线程 | 栈 | 位置 |
|---|---|---|
| `ota_srv` | 24,576 | `ota.c:1159` |
| `ota_cloud` worker | 12,288 | `ota_cloud.c:72,114` |
| HTTP server（per client × 4） | 6,144 ×4 = 24,576 | `prj.conf:121,124` |
| `net_socket_service` | 10,240 | `prj.conf:100` |
| `sh_cmd`（/api/shell） | 6,144 | `api_dev.c:438` |
| 系统工作队列 | 6,144 | `prj.conf:90` |
| LVGL workqueue | 8,192 | kharon `prj.conf:45` |
| `led_status` | 4,096 | `led_status.c:224` |
| `netcheck` | 4,096 | `netcheck.c:45` |
| `sntp` | 4,096 | `time_sync.c:70` |
| net_mgmt event | 4,096 | `prj.conf:62` |
| main | 4,096 | 两边都是 |
| shell | 4,096 | `prj.conf:25` |
| `dns_hijack` | 3,072 | `dns_hijack.c:143` |
| Wi-Fi 扫描 workq | 2,048 | `wifi_link.c:187` |
| **合计** | **117,072** | |

### 5.4 绝对不能搬 PSRAM 的东西

1. **OTA 写 flash 的线程栈**（`ota_srv` 24 KB）——写 flash 时 PSRAM 不可访问。
2. **TLS 握手栈/`ota_cloud` 栈**——同理，且 mbedTLS 有大量临时缓冲。
3. **任何 ISR 会碰的数据**（Wi-Fi 中断、RMT、GPIO）。
4. **`panel_band` 可以缩，但不要放进 `.ext_ram`**：它只在启动/IO45 复位后用，留在内 RAM 更省事（3.84 KB）。

---

## 6. 外设与线程所有权

### 6.1 IO48（单颗 WS2812，RMT ch0）

| 现状 | 冲突 |
|---|---|
| kharon：`rgb48_on` + 40 ms `strip48_breath_frame()`，基色暖橙 `0xB0/0x48/0x00` | 两套 40 ms 写同一颗灯 → 颜色互踩、RMT 队列抖动 |
| portal：`led_status` 线程 40 ms，基色由 `link_state()` 决定（红/蓝/绿/紫） | 同上 |

**决策：`led_status` 唯一 owner。**
- 删掉 kharon 的 `pixels48/breath_base/breath_clk/strip48_*` 全部逻辑；
- UI 只读 `led_ctrl_is_on()` 显示"呼吸/熄灭"；
- LVGL 按钮从 `rgb48_toggle()` 改为 `led_ctrl_toggle()`；
- `led_status_test(color, ms)` 保留，作为云端/调试覆盖。
- RMT 通道不变：IO48 = ch0（板级 `rgb_led`），IO8 = ch1（app overlay `led_strip8`），互不干扰。

### 6.2 IO45（LCD_RST + KEY 复用）

硬件事实：按下 = 把面板 RST 拉低（硬复位），松开后才恢复。所以：

- `on_down`：`led_ctrl_toggle()`（只切灯，不做 UI 操作）
- `on_up`：`panel_reinit()` → `panel_fill(0)` → `ui_force_redraw()`

**新发现（必须修）**：现在 `CONFIG_KHARON_LCD_KEYS=n` 时 `keys_init()` 完全不跑，IO45 没人采样。但 IO45 仍接着面板 RST——**按一下屏就黑，且不会恢复**。`nokeys.conf` 变体今天就有这个隐患。

**决策：IO45 的采样与 `KHARON_LCD_KEYS` 解耦，永远开。** `KHARON_LCD_KEYS` 只控制 IO19/IO20/IO14（会抢 USB 焊盘的那三个）。

`led_ctrl` 侧不需要改：它用 `DT_ALIAS(sw0)`，而 kharon overlay 把 `/buttons` 置 `disabled` → `HAS_KEY=0`，`led_ctrl_poll()` 恒 false（`led_ctrl.c:25-34,80-110` `[源码]`），不会和 kharon 自己的轮询打架；`led_ctrl_set/toggle/is_on` 仍然可用 `[源码]`。

### 6.3 IO8 八颗 WS2812

kharon 独占（RMT ch1）。portal 没有第二路灯，无冲突。保留 `strip8_apply()` 与 8 档亮度。

### 6.4 IO19 / IO20（原生 USB D-/D+）

- 板级 console = `usb_serial`（`chosen zephyr,console/shell-uart`），portal 的 `portal status` / `net iface` 全在它上面；
- 这两根一旦配成 GPIO 输入，USB 控制台立刻掉线。

**决策：合并默认 `CONFIG_KHARON_LCD_KEYS=n`**（保留控制台，牺牲三位置开关），Kconfig 默认值也从 `y` 改成 `n`；需要按键时用 `keys.conf` 变体显式 `=y`。`nokeys.conf` 保留但变成 no-op（留着兼容旧构建命令）。

### 6.5 LVGL 线程安全（本轮读代码发现的真实缺陷）

- `LV_Z_RUN_LVGL_ON_WORKQUEUE=y` 时 LVGL 跑在专用 workqueue；`Kconfig:161-169` 会 imply `LV_Z_LVGL_MUTEX` `[源码]`。
- 但 kharon 现在从**按键线程**直接调 `ui_refresh()`（`main.c:409,426,437,450`），里面是 `lv_label_set_text_fmt / lv_obj_set_style_*`——**跨线程改 LVGL 对象**，没有加锁。
- LVGL 堆一旦搬进 PSRAM，这类竞态造成的堆元数据损坏会更难查（crash 现场在 PSRAM 里）。

**决策**：所有非 LVGL 线程只写 `atomic_t` / 一个 `ui_dirty` 标志；`ui_timer_cb`（300 ms，LVGL 线程）统一读状态并刷新。`ui_build()` 与任何 `lv_*` 调用外加 `lvgl_lock()/lvgl_unlock()` 包一层（`LV_Z_LVGL_MUTEX` 已 imply）。这条也顺带修掉"启动时 main 建 UI、workqueue 同时跑 timer"的隐患。

### 6.6 线程优先级（改后）

| 线程 | 优先级 | 说明 |
|---|---|---|
| `led_status` | 2 | 保持 portal 实测值（7 会被 Wi-Fi 挤掉帧，见 `led_status.c:198-224` 注释） |
| LVGL workqueue | **5**（默认 0 必须改） | 0 是协作级，会压住 Wi-Fi 收包（`modules/lvgl/Kconfig:179-183` 默认 0 `[源码]`） |
| main | 0 → 编排完 `return 0` | 不再永久占用 |
| kharon 按键/心跳线程 | 7 + 2 KB | 15 ms 轮询；只做 GPIO 采样与 `ui_dirty` |
| `ota_srv` / `cloud` | 7 | portal 原值 |

---

## 7. 代码落位与构建

### 7.1 目录（保持 portal 的 l0/l1/l2，避免改 include）

```
kharon_lcd/
├─ CMakeLists.txt                 # 合并后的源清单 + sections-rom.ld
├─ prj.conf                       # 合并配置（附录 A）
├─ sysbuild.conf                  # 新增：mcuboot + MOVE
├─ keys.conf                      # 新增：KHARON_LCD_KEYS=y 变体
├─ sections-rom.ld                # 从 portal 迁入（HTTP 资源 iterable section）
├─ boards/esp32s3_korvo_esp32s3_procpu.overlay   # + psram0 size
├─ docs/merge-s3-wifi-portal-plan.md             # 本报告
└─ src/
   ├─ main.c                      # kharon 编排（重写入口）
   ├─ ui.c / ui.h                 # 可选：把 UI 从 main.c 拆出（降低单文件复杂度）
   ├─ portal_cfg.h                # portal l2 常量
   ├─ l0/  cloud_ops.c ops.c ota.c ota.c ota_cloud.c (+ .h)
   ├─ l1/  api_dev.c api_wifi.c http_core.c page.c pages.h selftest.c shell_cmds.c (+ .h)
   └─ l2/  cred.c dns_hijack.c led_ctrl.c led_status.c netcheck.c
           portal_ap.c time_sync.c wifi_link.c wifi_scan.c (+ .h)
```

### 7.2 CMakeLists.txt（建议全文）

```cmake
cmake_minimum_required(VERSION 3.20.0)
set(KCONFIG_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(kharon_lcd)

set(APP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_sources(app PRIVATE
    src/main.c
    # ---- L0 平台后端
    src/l0/cloud_ops.c
    src/l0/ops.c
    src/l0/ota.c
    src/l0/ota_cloud.c
    # ---- L1 接口层
    src/l1/api_dev.c
    src/l1/api_wifi.c
    src/l1/http_core.c
    src/l1/page.c
    src/l1/selftest.c
    src/l1/shell_cmds.c
    # ---- L2 服务层
    src/l2/cred.c
    src/l2/dns_hijack.c
    src/l2/led_ctrl.c
    src/l2/led_status.c
    src/l2/netcheck.c
    src/l2/portal_ap.c
    src/l2/time_sync.c
    src/l2/wifi_link.c
    src/l2/wifi_scan.c
)

# 顺序 = 层间依赖顺序（同名头以先出现的目录为准）
target_include_directories(app PRIVATE
    ${APP_SRC}/l1
    ${APP_SRC}/l2
    ${APP_SRC}/l0
    ${APP_SRC}
)

# HTTP 资源：服务名动态拼 section，缺这行链接期 undefined
zephyr_linker_sources(SECTIONS ${CMAKE_CURRENT_SOURCE_DIR}/sections-rom.ld)
```

- **不要**再写 `src/breath_sync.c`；`breath_sync.h` / `ota_engine.h` 由 `elab-app-common` module 的 `zephyr_include_directories(include)` 提供。
- `pages.h` 已是生成好的（10 KB），本次不引入 `tools/gen_pages.py` 依赖。

### 7.3 breath_sync 去重 + module 注入

- 本地 `src/breath_sync.c` 与 module 版本 **字节相同**（SHA256 一致）`[实测]` → 删除本地副本无功能风险。
- 删除后必须保证构建挂了 `elab-app-common`，否则 `breath_*` / `ota_engine_*` 全部未解析。
- **不能只依赖 IDE provider 的 CMake 变量**（sysbuild 的子镜像不继承，见 §2.3）。构建脚本统一导出环境变量：

```powershell
$env:ZEPHYR_EXTRA_MODULES = "$ws\kharon-boards;$ws\elab-app-common"
```

### 7.4 `main()` 合成顺序（唯一入口）

```c
int main(void)
{
    /* 0) 前置断言：PSRAM 必须活着，否则后面碰 .lvgl_buf 直接炸 */
    __ASSERT(esp_psram_is_initialized(), "PSRAM init failed");

    /* 1) 面板/背光自检（kharon 原逻辑，panel_band 缩到 8 行） */
    lcd_boot_selftest();

    /* 2) 灯：先把呼吸时钟跑起来（此时未授时 → 等级 0、半亮） */
    led_clock_start();

    /* 3) LVGL UI 尽早出图（ui_build 内部 lvgl_lock） */
    ui_build();

    /* 4) 网络事件回调 + APSTA 接口检查（顺序照 portal main.c:155-174） */
    portal_events_register();
    if (ap_iface_get() == NULL || link_sta_iface() == NULL) { /* 报错并继续本地功能 */ }

    /* 5) NVS：settings_init/load → ops_boot_init → cred_migrate_legacy */
    portal_settings_init();

    /* 6) OTA：ota_srv_start → cloud_ops_bind → ota_cloud_start */
    portal_ota_init();

    /* 7) AP + DNS 劫持 + HTTP（AP up 事件里才起 DHCP，见 main.c:73-78） */
    enable_softap();
    start_dns_hijack();
    http_server_start();

    /* 8) 自动连 + RSSI 采样（连接跑在系统工作队列，不挡主线程） */
    link_boot_autoconnect();
    link_rssi_sampling_start();

    /* 9) IO45 监控线程（永远开）+ 可选 IO19/20/14 */
    k_thread_create(&io_tcb, io_stack, ..., io_thread, ...);  /* prio 7, 2 KB, 15 ms */

    /* 10) 原 main 里的 500/1500/1500 ms 自检挪到 delayed work（+5 s），
     *     避免开机 3.5 s 内 UI 不响应触摸 */
    k_work_schedule(&selftest_work, K_SECONDS(5));

    return 0;   /* 主线程退出，栈回收 */
}
```

顺序上的两个硬约束（来自 portal 源码注释，不能改）：
- `settings_load()` 必须早于 `ops_boot_init()`（脏标志）与 `ota_srv_start()`（nonce 防重放）——`main.c:190-210`
- `enable_softap()` 必须晚于 Wi-Fi 驱动就绪（portal 等 2 s）；DHCP 必须等 `AP_ENABLE_RESULT` 事件——`main.c:73-78,176-179`

### 7.5 UI 改造（最小集）

保留现有布局（标题条 / 8 灯进度条 / 一个按钮 / uptime），把 IO48 那两行换成门户状态：

| 原 | 新 |
|---|---|
| `IO48 RGB  BREATHING/OFF` | `WiFi <IDLE|CONNECTING|CONNECTED>  <ssid>  <ip>` |
| 按钮 `TOGGLE IO48 RGB` | 不变，回调改 `led_ctrl_toggle()` |
| 底部提示 | `AP S3-Portal  <n> client  ch<ch>`（`ap_client_count()` / `ap_current_channel()` `[源码]` `portal_ap.h:29-33`） |

数据源统一在 `ui_timer_cb` 里 `link_view_get(&v)` 取一次快照（`wifi_link.h:22-35`），避免 300 ms 内多次加锁。

### 7.6 OTA 常量参数化（必改，否则 6 MB 槽形同虚设）

| 常量 | 现值 | 改成 |
|---|---|---|
| `OTA_SLOT_MAX_BYTES` | `(1344*1024 - 64*1024)` = 1,310,720 | `(CONFIG_FLASH_LOAD_SIZE - 64*1024)`（6 MB 槽 → 6,225,920）`[源码]` `ota.h:44` |
| `RB_MAXSEG` | `6`（6×256 KB = 1.5 MB） | `((OTA_SLOT_MAX_BYTES / (256*1024)) + 1)` → 24+1 `[源码]` `ota.c:111` |
| 手工重签 `--slot-size` | 1,376,256 | **6,291,456**（或干脆删掉手工重签，用 Zephyr 自己的） |

`RB_MAXSEG` 变大后 `g_rb.seg[RB_MAXSEG][32]` 从 192 B 变 800 B，可忽略。

### 7.7 其它顺手要修的小缺陷（合并时一起做，避免二次动刀）

1. `led_status` 每 40 ms 调 `ota_snapshot_json()` 再 `strstr`（`led_status.c:132-138`），而该函数用**同一个 static `char buf[256]`**（`ota.c:1249-1262`）。HTTP handler 也在调它 → **数据竞争**，会偶发 JSON 串台。改法：给 `ota.h` 加 `bool ota_is_active(void)` / `int ota_stage_id(void)`，灯用这个，不再解析字符串。
2. kharon `main.c` 的 `ui_refresh()` 跨线程调用（§6.5）。
3. `keys_init()` 失败时只打日志，IO45 复位后没人救屏（新方案里 IO45 线程永远在，天然修掉）。

---

## 8. 配置决策（冲突逐条）

| 配置 | portal | kharon | 合并取值 | 理由 |
|---|---|---|---|---|
| `LOG_MODE_IMMEDIATE` | y | n | **n** | kharon 注释：立即模式在 ISR/工作队列并发时会写坏日志缓冲；代价是崩溃前最后几条日志可能丢 |
| `LOG_DEFAULT_LEVEL` | 3 | 3 | 3 | 一致 |
| `HEAP_MEM_POOL_SIZE` | 49152 | 默认 4096 | **49152** | TLS/x509/JSON 峰值；Gate 1 若余量 <20 KB 再降到 40960 |
| `MAIN_STACK_SIZE` | 4096 | 4096 | 4096 | 一致；main 只做编排 |
| `SYSTEM_WORKQUEUE_STACK_SIZE` | 6144 | 默认 | **6144** | Wi-Fi 连接调用链深（portal 实测溢出过） |
| `HTTP_SERVER_MAX_CLIENTS` | 4 | — | **4**（Gate 2 可降 2） | 配网并发；先保功能 |
| `HTTP_SERVER_STACK_SIZE` | 6144 | — | 6144 | handler 要拼 status JSON + Basic Auth |
| `SHELL_BACKEND_DUMMY_BUF_SIZE` | 2048 | — | 2048 | `/api/shell` 输出 |
| `NET_SOCKETS_SERVICE_STACK_SIZE` | 10240 | — | 10240 | DHCP+DNS+HTTP+mDNS 回调同线程 |
| `MBEDTLS_PSA_KEY_SLOT_COUNT` | 4 | — | 4 | 静态 .bss，省 ~10 KB |
| `NET_MAX_CONTEXTS` / `NET_MAX_CONN` | 32 / 32 | — | 32 / 32（Gate 2 可降 24） | iOS/Android captive 探测会瞬间占满 16 |
| `ZVFS_POLL_MAX` | 16 | — | 16 | 4 个服务 → 默认 3 必失败 |
| `NET_BUF_RX/TX_COUNT` | 32 / 32 | — | 32 / 32 | 每池 4 KB，成本不高 |
| `ESP32_WIFI_STA_POWER_SAVE_NONE` | y | — | y | APSTA 单射频，modem sleep 会"无故掉线" |
| `WIFI_MGMT_BSS_MAX_IDLE_TIME` | 600 | — | 600 | 同上 |
| `KHARON_LCD_KEYS` | — | y | **n** | 默认保 USB 控制台；`keys.conf` 变体再开 |
| `INPUT_GPIO_KEYS` | — | n | **n** | 驱动会在 SYS_INIT 抢 IO19/20 |
| `LV_Z_LVGL_WORKQUEUE_PRIORITY` | — | 默认 0 | **5** | 0 会压 Wi-Fi |
| `LV_Z_VDB_SIZE` | — | 20 | 20 | 26,880 B，PSRAM |
| `LV_Z_MEM_POOL_SIZE` | — | 32768 | 32768 | PSRAM |
| `LV_Z_VDB_CUSTOM_SECTION` / `..._MEMORY_POOL_CUSTOM_SECTION` | — | — | **y / y** | 落 `.lvgl_buf` / `.lvgl_heap` |
| `ESP_SPIRAM` / `MODE_OCT` / `SPEED_80M` | — | — | **y / y / y** | 8 MB PSRAM |
| `ESPTOOLPY_FLASHSIZE_16MB` | — | 缺（2 MB） | **y**（板级） | 修既有缺陷 |
| `ESPTOOLPY_OCT_FLASH` | — | — | **n** | quad flash |
| `ESP32_WIFI_HEAP_SPIRAM` | — | — | **n**（Gate 2 再评估） | 先保守 |
| `ESP32_WIFI_NET_ALLOC_SPIRAM` | — | — | **n**（Gate 2 再评估） | 同上 |

> **不要**把 `KHARON_LCD_KEYS` 与 `INPUT_GPIO_KEYS` 同时打开：前者是 app 轮询，后者是驱动接管，两个都会配 IO19/20，且驱动在 SYS_INIT 阶段就动手，控制台在你看到日志之前就掉了。

---

## 9. 构建、烧录、版本

### 9.1 工具链现状（更正）

- SDK 路径：`<zephyr-sdk>`
- xtensa 工具链在 **`gnu\xtensa-espressif_esp32s3_zephyr-elf`**（不在 SDK 顶层），`gcc 14.3.0`，可执行 `[实测]`
- west：`kharon-ide\.deps\venv\Scripts\west.exe` 存在 `[实测]`
- 结论：**编译验证是可行的**，Gate 0 不需要额外装工具链。

### 9.2 建议的构建脚本（放 `kharon_lcd/build.ps1`，避免再出现"环境变量只在某个 shell 里"的问题）

```powershell
$ws = '<repo-root>\zephyr-workspace'
$env:ZEPHYR_BASE = "$ws\zephyr"
$env:ZEPHYR_SDK_INSTALL_DIR = '<zephyr-sdk>'
$env:ZEPHYR_EXTRA_MODULES = "$ws\kharon-boards;$ws\elab-app-common"   # 关键：子镜像也继承
$deps = '<repo-root>\kharon-ide\.deps'
$env:PATH = "$deps\tools\cmake\cmake-3.30.2-windows-x86_64\bin;$deps\tools\ninja;$deps\tools\ccache\ccache-4.14.3-windows-x86_64;$deps\venv\Scripts;$env:PATH"

$app = "$ws\applications\esp32s3\kharon_lcd"
$out = "$ws\build\esp32s3\kharon_lcd\portal"

& "$deps\venv\Scripts\west.exe" build --sysbuild --pristine -b esp32s3_korvo/esp32s3/procpu -d $out $app
```

变体：末尾加 `-- -DEXTRA_CONF_FILE=$app\keys.conf`。

### 9.3 首次整片烧录（顺序不能省）

```powershell
# 1) 整片擦除（NVS 搬家 + simple-boot → mcuboot 布局）
& "$deps\venv\Scripts\west.exe" flash -d $out --erase -- --esp-device COM11
# 2) 若 runner 没把 mcuboot 一起写进去，单独补：
& "$deps\venv\Scripts\west.exe" flash -d $out\mcuboot -- --esp-device COM11
```

判据：启动日志出现 mcuboot 横幅 + app 从 `0x20000` 起；`Detected size(16384k)` 不再报"配置 8192k"。

### 9.4 版本与重签

- Zephyr 自己签名时 `--slot-size` 是从 **slot1_partition 的 reg** 自动取的（`cmake/mcuboot.cmake:89-107`），换表后自动变 6,291,456，不需要改。
- `kharon-ide/tools/zephyr/build_ota.ps1` 是给 **s3_wifi_portal + devkitc** 写的一次性脚本（`build_ota.ps1:33,68,100`），合并后**不要直接复用**：board 名、app 路径、slot-size、`env.ps1`/`.venv` 全是旧坐标。
- 若要保留"改版本不全量重编"的收益，新脚本必须：`--slot-size 6291456`、`--header-size 0x20`、`--align 4`、key 用 `bootloader/mcuboot/root-rsa-2048.pem`（与 sysbuild 强制的一致，见 portal `mcuboot.conf:26-27` `[源码]`）。

---

## 10. 验证门（Gate 0–4）

> 原则：每一关都要有"通过判据"和"回退动作"，不允许"感觉能跑"。

### Gate 0：PSRAM + mcuboot 最小冒烟（不改业务代码）

- 动作：只改板级 dts/defconfig + app overlay（psram0 size）+ prj.conf 的 PSRAM/FLASH 段，业务代码不动（kharon 现有 UI 原样）。
- 通过判据：
  1. mcuboot 镜像构建成功、app 落在 `0x20000`；
  2. 启动日志 `Detected size(16384k)` 与配置一致；
  3. `esp_psram_get_size()` 打印 8 MB；`.ext_ram_end - _ext_ram_start` 通过 ASSERT；
  4. LVGL 正常出图（此时 VDB 已在 PSRAM）。
- 失败回退：`SPIRAM_SPEED_80M` → `40M`；`SPIRAM_MODE_OCT` 确认没被误配成 QUAD；仍失败则 `ESP_SPIRAM=n` 回 4 MB 表继续其余工作（但合并不能交付）。

### Gate 1：只并 portal（keys=n，UI 仍为 kharon 原版）

- 动作：拷源码 + CMake + prj.conf 全量 + 删本地 breath_sync；`KHARON_LCD_KEYS=n`。
- 通过判据：
  1. 构建内存表：`iram + dram` 合计 **< 377 KB**（留 20 KB 余量）；
  2. 启动后 AP 可见、网页可开、`/api/status` 正常；
  3. LVGL 界面不卡死、触摸可用；
  4. 30 分钟不掉线、无 `stack overflow` / `Invalid BSA`。
- 失败回退：按 §4.6 依次开 `ESP_WIFI_HEAP_SPIRAM` → `ESP32_WIFI_NET_ALLOC_SPIRAM` → `HTTP_MAX_CLIENTS=2`；再不行降 `HEAP_MEM_POOL_SIZE` 到 40960。

### Gate 2：降载与吞吐复测

- 动作：按 Gate 1 需要决定是否开两级杠杆；把 LVGL workqueue 优先级定 5；`panel_band` 缩 8 行。
- 判据：页面吞吐不低于基线 **177 kbit/s** 的 80%（≥142 kbit/s）；OTA 上传期间 UI 不崩（允许卡顿）；`led` 日志 `fails=0`。

### Gate 3：功能对人（UI + 按键 + 灯）

- 判据：IO45 按下→屏复位→松手自动恢复；IO48 颜色随链路（红/蓝/绿/紫）；IO8 8 档亮度可用；触摸按钮切灯；`portal status` 在 USB 控制台可用（keys=n 时）。
- 失败回退：IO45 恢复走"软复位"（只发 SWRESET，不依赖硬件 RST）作为兜底。

### Gate 4：OTA 全链路

- 判据：本地推送 → `stage=recv/verify/ready` → 重启进新槽 → `confirmed`；断电/断网触发 60 s 自检失败 → `revert` 回旧槽；重签镜像版本号 `1.<n>.0` 与 `OTA_LOCAL_VERSION` 一致。
- 失败回退：MOVE 模式下把旧槽打 pending 可回滚（portal `sysbuild.conf:28-37` 的实测结论）；必要时整片重烧。

---

## 11. 风险登记

| 级别 | 风险 | 触发条件 | 处置 |
|---|---|---|---|
| P0 | 合并后 DRAM 溢出 | Gate 1 内存表 > 397 KB | §4.6 三级降载；极端情况砍 `SHELL`/`NET_SHELL`（省栈 + flash） |
| P0 | PSRAM 初始化失败但无 panic | 硬件/时序/供电 | main 前置 `__ASSERT`；Gate 0 必须看到 8 MB 日志 |
| P0 | mcuboot 看不到新分区表 | 只在 app overlay 改表 | 表放板级 dts（§3.5 F1） |
| P1 | OTA 写 flash 时 LVGL 碰 PSRAM | 升级窗口 UI 正在刷 | 升级窗口 `lvgl_lock` 暂停 timer；OTA 栈留内 RAM |
| P1 | 旧凭据失效被误判"Wi-Fi 坏了" | NVS 偏移变化 | 首次配网写进 README + 屏上提示 |
| P1 | IO48 双写导致灯抖 | 忘记删 kharon 呼吸 | Gate 3 看 `led` 日志 + 肉眼 |
| P1 | LVGL 跨线程改对象 | 沿用旧 `ui_refresh` 调用点 | §6.5 统一到 timer |
| P2 | 背光不出光 | 模组硬件 | 不阻塞合并；UI 功能用 USB 日志验收 |
| P2 | APSTA 扫描期间 AP 短暂不可见 | 单射频 | 保留 portal 的信道对齐逻辑（`link_align_step`） |

---

## 附录 A：建议的完整 `prj.conf`

> 以 kharon 现有为底，追加 portal 段；冲突项按 §8 取值。

```conf
# ===== 基础 =====
CONFIG_CONSOLE=y
CONFIG_SERIAL=y
CONFIG_UART_CONSOLE=y
CONFIG_LOG=y
CONFIG_LOG_MODE_IMMEDIATE=n
CONFIG_LOG_DEFAULT_LEVEL=3
CONFIG_ASSERT=y
CONFIG_STACK_SENTINEL=y
CONFIG_MAIN_STACK_SIZE=4096

# ===== GPIO / I2C / SPI / 显示 / 触摸 =====
CONFIG_GPIO=y
CONFIG_I2C=y
CONFIG_SPI=y
CONFIG_DISPLAY=y
CONFIG_MIPI_DBI=y
CONFIG_MIPI_DBI_SPI=y
CONFIG_ST7789V=y
CONFIG_INPUT=y
CONFIG_INPUT_CST8XX=y
CONFIG_INPUT_MODE_THREAD=y
CONFIG_INPUT_CST8XX_PERIOD_MS=100
CONFIG_INPUT_GPIO_KEYS=n

# ===== WS2812 =====
CONFIG_LED_STRIP=y
CONFIG_PULSE_IO=y
CONFIG_WS2812_STRIP_PULSE_IO=y

# ===== LVGL（缓冲 + 堆进 PSRAM） =====
CONFIG_LVGL=y
CONFIG_LV_Z_AUTO_INIT=y
CONFIG_LV_Z_RUN_LVGL_ON_WORKQUEUE=y
CONFIG_LV_Z_LVGL_WORKQUEUE_STACK_SIZE=8192
CONFIG_LV_Z_LVGL_WORKQUEUE_PRIORITY=5
CONFIG_LV_Z_BITS_PER_PIXEL=16
CONFIG_LV_Z_BUFFER_ALLOC_STATIC=y
CONFIG_LV_Z_VDB_SIZE=20
CONFIG_LV_Z_PARTIAL_REFRESH=y
CONFIG_LV_Z_VDB_CUSTOM_SECTION=y
CONFIG_LV_Z_VDB_ALIGN=64
CONFIG_LV_Z_MEM_POOL_SYS_HEAP=y
CONFIG_LV_Z_MEMORY_POOL_CUSTOM_SECTION=y
CONFIG_LV_Z_MEM_POOL_SIZE=32768
CONFIG_LV_COLOR_DEPTH_16=y
CONFIG_LV_USE_LABEL=y
CONFIG_LV_USE_BAR=y
CONFIG_LV_USE_BUTTON=y
CONFIG_LV_USE_ARC=y
CONFIG_LV_USE_SLIDER=y
CONFIG_LV_FONT_MONTSERRAT_14=y
CONFIG_LV_FONT_MONTSERRAT_28=y
CONFIG_LV_Z_POINTER_FROM_CHOSEN_TOUCH=y
CONFIG_LV_Z_POINTER_INPUT=y

# ===== 应用开关 =====
CONFIG_KHARON_LCD_KEYS=n

# ===== PSRAM =====
CONFIG_ESP_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y
CONFIG_ESP_SPIRAM_MEMTEST=y

# ===== Shell =====
CONFIG_SHELL=y
CONFIG_SHELL_BACKEND_SERIAL=y
CONFIG_SHELL_STACK_SIZE=4096
CONFIG_SHELL_BACKEND_DUMMY=y
CONFIG_SHELL_BACKEND_DUMMY_BUF_SIZE=2048

# ===== 网络基础 =====
CONFIG_NETWORKING=y
CONFIG_NET_IPV4=y
CONFIG_NET_IPV6=n
CONFIG_NET_TCP=y
CONFIG_NET_UDP=y
CONFIG_NET_SOCKETS=y
CONFIG_NET_DHCPV4=y
CONFIG_NET_DHCPV4_SERVER=y
CONFIG_NET_DHCPV4_SERVER_OPTION_DNS_ADDRESS="192.168.4.1"
CONFIG_NET_DHCPV4_SERVER_OPTION_CAPTIVE_PORTAL=y
CONFIG_NET_IF_MAX_IPV4_COUNT=2
CONFIG_NET_DHCPV4_SERVER_ADDR_COUNT=16
CONFIG_NET_DHCPV4_SERVER_ADDR_LEASE_TIME=900
CONFIG_NET_DHCPV4_SERVER_ADDR_DECLINE_TIME=120
CONFIG_NET_DHCPV4_SERVER_ICMP_PROBE_TIMEOUT=200
CONFIG_NET_MGMT=y
CONFIG_NET_MGMT_EVENT=y
CONFIG_NET_MGMT_EVENT_INFO=y
CONFIG_NET_MGMT_EVENT_QUEUE_SIZE=16
CONFIG_NET_MGMT_EVENT_STACK_SIZE=4096
CONFIG_NET_PKT_RX_COUNT=16
CONFIG_NET_PKT_TX_COUNT=16
CONFIG_NET_BUF_RX_COUNT=32
CONFIG_NET_BUF_TX_COUNT=32
CONFIG_NET_LOG=y
CONFIG_NET_SHELL=y
CONFIG_ZVFS_POLL_MAX=16
CONFIG_NET_MAX_CONTEXTS=32
CONFIG_NET_MAX_CONN=32
CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=6144
CONFIG_NET_SOCKETS_SERVICE_STACK_SIZE=10240

# ===== Wi-Fi APSTA =====
CONFIG_WIFI=y
CONFIG_NET_L2_WIFI_MGMT=y
CONFIG_WIFI_NM=y
CONFIG_WIFI_USAGE_MODE_STA_AP=y
CONFIG_WIFI_MGMT_AP_MAX_NUM_STA=8
CONFIG_ESP32_WIFI_STA_POWER_SAVE_NONE=y
CONFIG_WIFI_MGMT_BSS_MAX_IDLE_TIME=600

# ===== HTTP server / mDNS =====
CONFIG_HTTP_SERVER=y
CONFIG_HTTP_SERVER_VERSION_1=y
CONFIG_HTTP_SERVER_MAX_CLIENTS=4
CONFIG_HTTP_SERVER_STACK_SIZE=6144
CONFIG_HTTP_SERVER_RESOURCE_WILDCARD=y
CONFIG_MDNS_RESPONDER=y
CONFIG_DNS_RESOLVER=y
CONFIG_MDNS_RESOLVER=y
CONFIG_NET_HOSTNAME_ENABLE=y
CONFIG_NET_HOSTNAME="s3portal"

# ===== 凭据 / NVS =====
CONFIG_FLASH=y
CONFIG_FLASH_MAP=y
CONFIG_FLASH_PAGE_LAYOUT=y
CONFIG_NVS=y
CONFIG_SETTINGS=y
CONFIG_SETTINGS_NVS=y
CONFIG_WIFI_CREDENTIALS=y
CONFIG_WIFI_CREDENTIALS_MAX_ENTRIES=8
CONFIG_WIFI_CREDENTIALS_CONNECT_STORED=n
CONFIG_WIFI_CREDENTIALS_SHELL=n

# ===== 内存 =====
CONFIG_HEAP_MEM_POOL_SIZE=49152

# ===== OTA（mcuboot 双槽 + MOVE） =====
CONFIG_BOOTLOADER_MCUBOOT=y
CONFIG_IMG_MANAGER=y
CONFIG_MCUBOOT_IMG_MANAGER=y
CONFIG_IMG_ERASE_PROGRESSIVELY=y
CONFIG_IMG_ENABLE_IMAGE_CHECK=y
CONFIG_IMG_BLOCK_BUF_SIZE=512
CONFIG_STREAM_FLASH=y
CONFIG_REBOOT=y

# ===== 对时 / 出网自检 =====
CONFIG_SNTP=y
CONFIG_HTTP_CLIENT=y

# ===== 诊断 =====
CONFIG_THREAD_MONITOR=y
CONFIG_THREAD_STACK_INFO=y
CONFIG_NET_CONNECTION_MANAGER_MONITOR_STACK_SIZE=1024

# ===== 安全（OTA PSK + 公网 TLS） =====
CONFIG_PSA_WANT_ALG_HMAC=y
CONFIG_PSA_WANT_KEY_TYPE_HMAC=y
CONFIG_NET_SOCKETS_SOCKOPT_TLS=y
CONFIG_TLS_CREDENTIALS=y
CONFIG_MBEDTLS=y
CONFIG_MBEDTLS_SSL_PROTO_TLS1_2=y
CONFIG_MBEDTLS_SSL_SESSION_TICKETS=y
CONFIG_MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED=y
CONFIG_MBEDTLS_CIPHERSUITE_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256=y
CONFIG_MBEDTLS_PSA_KEY_SLOT_COUNT=4
CONFIG_PSA_WANT_ECC_SECP_R1_256=y
CONFIG_MBEDTLS_X509_CRT_PARSE_C=y
CONFIG_MBEDTLS_PEM_PARSE_C=y
CONFIG_JSON_LIBRARY=y
```

`sysbuild.conf`（新增）：

```conf
SB_CONFIG_BOOTLOADER_MCUBOOT=y
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET=n
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_MOVE=y
```

---

## 附录 B：源码证据索引

| 主题 | 位置 |
|---|---|
| IRAM/DRAM 同一片 SRAM | `zephyr/soc/espressif/esp32s3/default.ld:669-676`；`memory.h:44-47,121-131` |
| simple-boot vs mcuboot 的 flash 段长 | `default.ld:81-92` |
| mcuboot 为 app 预留的 SRAM | `memory.h:57-89` |
| PSRAM 段与 KEEP | `default.ld:1146-1196`；容量 ASSERT `:1253` |
| PSRAM 初始化失败静默 | `soc/espressif/common/esp_psram.c:81-135` |
| PSRAM Kconfig 默认/尺寸/速率 | `soc/espressif/common/Kconfig.spiram:9-12,23-28,74-77,83-105` |
| LVGL 段标签 | `modules/lvgl/lvgl.c:107-128`；`lvgl_mem.c:17-24` |
| LVGL workqueue 优先级默认 0 | `modules/lvgl/Kconfig:161-185` |
| LVGL 内存 Kconfig | `modules/lvgl/Kconfig.memory:16-59,121-146` |
| SPI 无 DMA → PIO / DMA 需中转 | `drivers/spi/spi_esp32_spim.c:213-236,352,380` |
| spi2 无 dma-enabled | `dts/xtensa/espressif/esp32s3/esp32s3_common.dtsi:430-438` |
| flash 擦写粒度 | 同上 `:235-238` |
| FLASH 默认 2 MB / 16 MB | `soc/espressif/common/Kconfig.esptool:152-171`；80 MHz 默认 `:91-96` |
| oct flash 与 PSRAM 独立 | `Kconfig.esptool:6-14` |
| slot-size 从 DT 取 | `zephyr/cmake/mcuboot.cmake:89-107` |
| trailer 公式 | `bootloader/mcuboot/boot/zephyr/CMakeLists.txt:763-793` |
| 超槽闸门 | `bootloader/mcuboot/scripts/imgtool/image.py:467-476` |
| xtensa 不用 FLASH_LOAD_SIZE | 全树 grep：仅 ARM/RISC-V/OpenRISC/部分 SoC linker 使用 |
| kharon 内存表 | `.work/lcd-build3.log:322-324` |
| 当前分区表（4 MB） | `zephyr/dts/vendor/espressif/partitions_0x0_amp_4M.dtsi` |
| 板级 8 MB / amp 表 | `kharon-boards/boards/espressif/esp32s3_korvo/esp32s3_korvo_procpu.dts:13,61-64` |
| module 注入 | `kharon-ide/providers/official/zephyr/west/provider.yaml:77`；`elab-app-common/CMakeLists.txt:7-13` |
| portal 线程栈 | `ota.c:1159`、`ota_cloud.c:72`、`api_dev.c:438`、`dns_hijack.c:143`、`led_status.c:224` 等 |
| portal 的 DRAM 曾溢出 | `s3_wifi_portal/prj.conf:162-166` |
| OTA 常量 | `s3_wifi_portal/src/l0/ota.h:44`；`ota.c:111` |
| 旧构建脚本的硬编码 | `kharon-ide/tools/zephyr/build_ota.ps1:33,68,100` |
| 灯/键/IO | `kharon_lcd/src/main.c:405-509`；`s3_wifi_portal/src/l2/led_ctrl.c:25-34,80-130` |
| LVGL 跨线程改对象（缺陷） | `kharon_lcd/src/main.c:409,426,437,450` |
| `ota_snapshot_json` 共享 static buf（缺陷） | `ota.c:1249-1262`；`led_status.c:132-138` |

---

## 12. 决策记录（2026-11-23 已拍板，实施依据）

用户对 §0 开放项的最终决策，实施时以本节为准（与正文冲突时以本节优先）：

| 编号 | 决策点 | 结论 | 落地含义 |
|---|---|---|---|
| D1 | 分区表 | **候选 B 落地，assets 暂空** | slot 6144 KB×2；storage **1024 KB** @0xC20000；assets **2880 KB** @0xD20000（预留、不挂 FS）；coredump 64 KB @0xFF0000。合计正好 16 MB，无空洞。文件：`kharon-boards/boards/espressif/esp32s3_korvo/partitions_kharon_16m.dtsi` |
| D2 | bootloader | **接受 sysbuild + mcuboot(swap-move)** | 首次整片重烧；NVS 搬家导致已存 Wi-Fi 凭据失效，需重新配网一次 |
| D3 | `CONFIG_KHARON_LCD_KEYS` | **默认 n** | IO19/IO20 留给原生 USB 控制台；IO14 三键功能暂不起用；IO45 改为常轮询（见 D5） |
| D4 | portal 代码落位 | **两步走：先 a 复制跑通到 Gate 2，再 b module 化** | 本阶段直接复制 `l0/l1/l2` 进 kharon_lcd；module 化放到 Gate 2 之后单独做 |
| D5 | IO48 归属 | **合并**：`led_status` 为唯一 owner，呼吸作为其 pattern | 不保留 kharon 原有的独立 48 灯循环；未联网=呼吸、配网中/已连接=对应灯效 |
| D6 | AP 身份 | **品牌化**：SSID `Kharon-LCD`，hostname `kharon-lcd`，PSK 暂沿用 `s3portal123` | 改 `portal_cfg.h` 中的常量，配网页与 DNS 劫持文案同步 |
| D7 | `build_ota.ps1` | **废弃** | 不再维护 devkitc 写死的手工重签；OTA 走设备 web 页 + IDE 链路 |
| D8 | 执行分工 | **助手负责编译+烧录+日志闭环** | 每步 `west build` → `west flash` → 串口日志取证；失败回退按 §10 |

### 12.1 实施顺序（与 §10 Gate 对应）

1. **G0**：16 MB 分区表 + `FLASHSIZE_16MB` + mcuboot sysbuild ⇒ 整片烧录，确认 mcuboot 起来、app 在 0x20000 运行。
2. **G0b**：PSRAM 8 MB 打开 + main 断言 ⇒ 日志见 8 MB 与 `.ext_ram` 落位。
3. **G1**：复制 portal 源码 + 合并 CMake/prj.conf ⇒ 记录 iram/dram 实测量。
4. **G2**：LVGL 缓冲/堆进 PSRAM、IO45 常轮询、IO48 pattern、AP 改名 ⇒ 实机功能验收。

### 12.2 已发现的额外构建阻塞（非文档设计问题）

用户级环境变量 `EXTRA_ZEPHYR_MODULES` 里残留了不存在的路径
`...\zephyr-workspace\elab-wifi-portal`。`zephyr/cmake/modules/zephyr_module.cmake:39`
会把 `EXTRA_ZEPHYR_MODULES`（CMake 变量/环境）与 `ZEPHYR_EXTRA_MODULES` **合并**，
因此即使 `ZEPHYR_EXTRA_MODULES` 只给了两个合法 module，sysbuild 顶层仍会因这个
幽灵路径 `FATAL_ERROR`（"is not a valid zephyr module"）。

处置：构建脚本 `zephyr-workspace/.work/kharon_build.ps1` 在**进程内**同时覆盖
`EXTRA_ZEPHYR_MODULES` 与 `ZEPHYR_EXTRA_MODULES`（只用 kharon-boards + elab-app-common），
不修改用户的全局环境变量（IDE 其它构建可能依赖它）。

> 这条同时印证了 §3.5 F9 的判断：sysbuild 的 module 解析对"环境残留"极其敏感，
> 构建脚本必须显式、完整地指定 module 集合，不能依赖继承。


---

## 13. 实施结果（2026-11-23 实测闭环）

本节记录 D1–D8 拍板后的真实执行结果，与 §10 的门禁结论逐条对应；所有数字均为本机实测，不是估算。

### 13.1 两个必须先修的环境/配置坑（决定性）

| # | 现象 | 根因（file:line） | 处置 |
|---|---|---|---|
| E1 | 合并版启动日志 APSTA ifaces not available (ap=0 sta=0)，
et_if: There is no network interface to work with!，SoftAP/HTTP/mDNS 全部起不来 | dts/xtensa/espressif/esp32s3/esp32s3_common.dtsi:72-75 的 wifi 节点是 status = "disabled"；drivers/wifi/esp32/Kconfig.esp32:4 的 WIFI_ESP32（default y）依赖 DT_HAS_ESPRESSIF_ESP32_WIFI_ENABLED。板级 dts 从未打开该节点 → CONFIG_WIFI_ESP32=n → 驱动一个 
et_if 都不注册 | 板级 dts 增加 &wifi { status = "okay"; };（kharon-boards/boards/espressif/esp32s3_korvo/esp32s3_korvo_procpu.dts）。这一条对 portal 之外的所有 Zephyr app 都成立：**Wi-Fi 射频必须在板级 dts 显式 enable** |
| E2 | west build --pristine / -p 报 invalid choice；$env:EXTRA_ZEPHYR_MODULES 覆盖不生效 | -p 必须带值（-p always）；$env: provider 在 pwsh 下对 CMake 子进程不可靠 | 构建脚本统一 -p always，module 覆盖用 [Environment]::SetEnvironmentVariable(...,'Process') |

### 13.2 内存账（合并后，mcuboot + 8 MB PSRAM + Wi-Fi）

| 版本 | FLASH | IRAM | DRAM | ext_dram(PSRAM) | 结论 |
|---|---|---|---|---|---|
| Gate 0b（无 portal） | 544,868 B | 62,124 (15.65%) | 168,352 (44.22%) | 1,472 KB | 基线 |
| Gate 1（portal 全量，Wi-Fi 未开） | 989,476 B | 70,084 (17.65%) | **366,768 (96.35%)** | 2,025,728 B | 只剩 13.9 KB，不可交付 |
| Gate 2（Wi-Fi 开 + 堆进 PSRAM） | 1,366,468 B | 80,704 (20.33%) | **349,896 (91.92%)** | 2,411,584 B | 余 30.8 KB，可跑 |

Gate 1→2 的 DRAM 反而下降，靠的是报告 §4.6 的前两个杠杆：

`
CONFIG_ESP_WIFI_HEAP_SPIRAM=y               # Wi-Fi 适配层走 smh_malloc(PSRAM)
CONFIG_ESP32_WIFI_NET_ALLOC_SPIRAM=y        # lwIP/Wi-Fi 收发缓冲也在 PSRAM
`

依据：drivers/wifi/esp32/Kconfig.esp32:30-49，HEAP_MEM_POOL_ADD_SIZE_ESP_WIFI
在 ESP_WIFI_HEAP_SYSTEM 下是 51200、在 ESP_WIFI_HEAP_SPIRAM 下是 25400；
kernel/Kconfig:681-692 说明实际堆取 max(HEAP_MEM_POOL_SIZE, ΣADD_SIZE)，
所以 HEAP_MEM_POOL_SIZE=49152 不用改，省下的 25.7 KB 全部来自"Wi-Fi 不再吃内部 RAM"。
CONFIG_SHARED_MULTI_HEAP=y 由驱动自动 select。

**这是本方案最主要的取舍**：Wi-Fi 收发缓冲进了 PSRAM，写 flash 的窗口内（OTA）PSRAM 不可访问，
必须在 Gate 4 实测"OTA 过程中链路是否掉/是否 panic"。若 Gate 4 失败，回退顺序是
ESP_WIFI_NET_ALLOC_SPIRAM → HTTP_SERVER_MAX_CLIENTS=2 → HEAP_MEM_POOL_SIZE=40960
→ 把 LVGL 的 .lvgl_heap(32 KB)/.lvgl_buf(26.9 KB) 用 zephyr_linker_sources(SECTIONS)
搬进 ext_ram_seg（预计再腾 59 KB，DRAM 降到约 76%）。

### 13.3 Gate 1/2 实机证据（COM11，USB Serial/JTAG）

启动链（kharon-g2 固件，完整日志见 .work/com11-g2.log）：

`
MCUboot 2nd stage bootloader / SPI Flash Size : 16MB / Loading image 0 - slot 0
octal_psram: density 64 Mbit ... Found 8MB PSRAM device / Speed: 80MHz / SPI SRAM memory test OK
PSRAM ready: 8388608 bytes
panel 240 x 280, driver st7789v@0, blanking_off rc=0
panel white fill rc=0
breath_sync ok: lut 0x51521ff6, period 4000000 us
LVGL ui built (LV_VERSION 9.5.0)
APSTA ifaces ready: ap=0x3fc9ddb8 sta=0x3fc9dd20
SoftAP "Kharon-LCD" is up, join it and open http://kharon-lcd.local/
portal_ap: DHCPv4 server up on 192.168.4.1
ops: boot #1, rst=other, previous run clean
portal_dns: dns hijack ready on udp/53
ota: image_ok=1 (PERMANENT upgrade mode, no self-confirm window)
ota: ota server listening on :8080 (proto v3, local ver 162)
ota_cloud: cloud ota started: hub=120.76.230.17:8443 dev=s3-0001 token=MISSING
kharon portal ready: AP=Kharon-LCD  url=http://kharon-lcd.local/
portal_selftest: self-test: 192.168.4.1 GET /api/wifi -> "HTTP/1.1 200"
`

运行 60 s 心跳（.work/com11-g2-hb.log），无 panic、无重启：

`
hb t=30s link=0 ip=0.0.0.0 rssi=0 reconn=0 frames=0 8x=1/8 led48=0 s8rc=0 touch=0 psram=8388608 ota=0
hb t=60s link=0 ip=0.0.0.0 rssi=0 reconn=0 frames=0 8x=1/8 led48=0 s8rc=0 touch=0 psram=8388608 ota=0
`

link=0 / ip=0.0.0.0 是预期：整片擦除把 NVS 清了，没有任何保存的 STA 凭据（D2 已接受）。
	ouch=0 是既有硬件问题（cst8xx: Failed reading chip id (-5)），与本次改动无关。

### 13.4 12 条决策的落地状态

| 决策 | 落地 | 证据 |
|---|---|---|
| D1 分区 B（6 MB×2 + storage 1 MB + assets 2880 KB） | ✅ | mcuboot 打印 SPI Flash Size : 16MB，slot0 写入  x20000，--erase 整片烧录 EXIT=0 |
| D2 sysbuild+mcuboot(swap-move)、首次整片重烧、需重配网 | ✅ | BOOT_SWAP_USING_MOVE=y；ops: boot #1 ... previous run clean；NVS lloc wra 0 即空 |
| D3 KHARON_LCD_KEYS=n | ✅ | 日志 keys armed: 1 (IO45 always, others=off) |
| D4 portal 先复制跑通（未 module 化） | ✅ | src/l0,l1,l2 24 个源文件直接进 app 源清单 |
| D5 IO48 合并，led_status 唯一 owner | ✅ | 合并后 main 不再写 IO48；日志 portal_led: led: strip blanked (KEY off) 与 led48=0 一致；led_status 改读 ota_is_active() 而非解析 JSON |
| D6 AP Kharon-LCD / hostname kharon-lcd / PSK 沿用 | ✅ | SoftAP "Kharon-LCD"、http://kharon-lcd.local/ |
| D7 废弃 uild_ota.ps1，OTA 只走 web + IDE | ✅ | ota server listening on :8080 (proto v3)，ota_cloud 已启动（	oken=MISSING 属未配云端 token，非缺陷） |
| D8 助手完成编译+烧录+日志验证 | ✅ | kharon-g2.log EXIT=0、kharon-flash-g2.log EXIT=0、com11-g2*.log |

### 13.5 合并 main 的编排（实际落地顺序，与 §7.4 一致）

`
PSRAM 断言 → 面板 init/白屏自检 → IO8 上电点亮 → touch_probe → led_clock_start
→ breath_selftest → [lvgl pause] ui_build [lvgl resume]
→ 注册 wifi/ipv4 net_mgmt 回调
→ 等 APSTA 两个 net_if 出现（≤5 s 轮询；实测 0.359 s 就绪）
→ enable_softap → start_dns_hijack → http_server_start
→ settings_subsys_init/settings_load → ops_boot_init → cred_migrate_legacy
→ ota_srv_start → cloud_ops_bind → ota_cloud_start
→ link_boot_autoconnect → link_rssi_sampling_start → 10 s 后 http_self_test("/api/wifi")
→ main 返回；supervisor 线程接管 IO45 轮询 / 心跳 / OTA 期间 lvgl_timer_handler_pause
`

> 关键修正：p_iface_get()/link_sta_iface() **不能在 main 一开头就查**。
> Wi-Fi 驱动的 
et_if 是驱动初始化时才注册的，Gate 1 第一版在 0.186 s 检查得到
> p=0 sta=0 并直接 return，导致门户全栈没启动。改为"轮询等接口出现"后才对齐 portal 原时序。

### 13.6 仍未闭合的项（Gate 3/4 与硬件）

1. **Gate 4（OTA ↔ PSRAM 共存）**：ESP_WIFI_HEAP_SPIRAM 把收发缓冲放进 PSRAM，而写 flash 期间 PSRAM 不可访问。需实测"网页上传固件 → 重启 → 新版本起来"全程不 panic，且链路不丢。这是本方案唯一的高风险项。
2. **触摸不可用**：cst8xx chip id = -5（I2C NACK）。LVGL 指针无输入源，但 UI 渲染/定时刷新正常。
3. **背光 IO18 不出光**：既有模组硬件问题，lanking_off rc=0 且面板自检通过。
4. main.c 里 rames 心跳计数恒为 0（只做占位，未接 LVGL 帧计数），无功能影响。
5. 首次上电需用 Kharon-LCD 热点配网一次（NVS 已清空）。

### 13.7 现场验收记录（2026-11-24）

**一、AP 客户端"已连接但转圈"的根因与修复（决定性）**

早期把 Wi-Fi 堆从 PSRAM 退回内部 RAM（`CONFIG_ESP_WIFI_HEAP_SYSTEM`）后，出现"手机连上 AP、
DHCP 不返回、配网页打不开"。在 `esp32s3/esp_adapter.c` 的 `wifi_malloc` 失败分支临时打印字节数取证：

```
<err> esp32_wifi_adapter: memory allocation failed: malloc 1700 B
<inf> kharon_lcd: hb t=240s ... heap=15904
```

失败的是 **1700 B 的接收缓冲**，而系统堆还剩 ~15.9 KB —— 不是总量不足，是 57 KB 的 `k_heap` 被
10 条静态 RX（约 16 KB，Kconfig 明确说明静态 RX 永远来自系统堆）+ 动态 TX/RX 缓冲切成碎片，
凑不出 1700 B 连续块。客户端一关联就丢 DHCP/ARP，表现为"连上了但一直转圈"；随后
`esp32_wifi: Failed to send packet: -5` 持续刷屏。

结论：**§13.2 的 `ESP_WIFI_HEAP_SPIRAM` 是必须的，不是可选项。**
最终配置（已写进 prj.conf）：
`CONFIG_ESP_WIFI_HEAP_SPIRAM=y` + `CONFIG_SHARED_MULTI_HEAP=y`，`HEAP_MEM_POOL_SIZE=57344`
（静态 RX 仍留在内部 RAM）。修复后心跳 `heap` 由 15.9 KB 升到 **32.0 KB**，客户端关联后数据面正常。

同时修掉一处配额回归：`NET_MAX_CONN` 12/16 会导致开机瞬间
`net_conn: Not enough connection contexts`（SNTP 首连失败），最终取 **20**，SNTP 一次成功（152 ms）。

**二、OTA 全链路（Gate 4 通过）**

| 环节 | 实测 |
|---|---|
| 推送 | 1.37 MB signed 镜像经 `POST /ota`（`:8080`）推入 slot1，约 50 KB/s，5 个 256 KB 续传检查点 |
| 校验 | `expected-sha256 MATCH` + `whole-sha256 MATCH (1366772 bytes)`（含 flash 回读），`verify=684 ms` |
| pending | `/api/ota/slots` 的 `swap` 由 `1`(`NONE`) 变 `3`(`PERM`)；slot0 trailer `copy_done=01 / image_ok=01` |
| 切换 | `POST /api/ota/reboot` → mcuboot **swap-move**，重启后直接读 flash：`slot0 = 0.0.164`、`slot1 = 0.0.0` |
| 稳定 | 再复位一次仍为 `0.0.164`，`confirmed=true`，8 s 内连回 LAN（`rssi=-20 / netcheck=200 / sntp=0`） |

两条容易误判的日志/字段，记在这里避免重复踩：
- `I (boot): Loading image 0 - slot 0` **不是**"没切槽"。swap-move 完成后新镜像本来就落在 slot0，
  bootloader 永远从 slot0 加载；判断是否切槽要看 `/api/ota/slots` 的版本或直接读 flash header。
- `mcuboot_swap_type()` 的枚举是 `NONE=1 / TEST=2 / PERM=3 / REVERT=4`，
  所以 `/api/ota/slots` 里的 `"swap":1` 表示**没有 pending**，不是"有 pending"。

**三、配网页写操作（局域网闭环）**

`/api/pw?pw=` 改口令 → 旧口令访问 `/api/status` 返回 401、新口令 200、再改回原口令正常；
`/api/saved` 返回已保存网络；`/api/connect` 在已连状态下返回 `already connected`（幂等）。
`disconnect / forget` 只能在 AP 客户端侧发起（发完即断链），随手机真机验收。

**四、收口**

- 验收用的临时改动已全部还原：`CMakeLists.txt` 的 `KHARON_DEMO_STA` 定义、`main.c` 里
  `#if KHARON_DEMO_STA` 播种段、`esp_adapter.c`（esp32s3 与误改的 esp32 两份）的字节数探针。
- 还原后重新全量编译（`g4`）并烧录，回归通过：无 `DEMO cred seeded`，
  `wifi_credentials: 1 saved network(s)`（沿用 NVS 里已存的凭据自动连网），
  `heap=32000`，`/api/status`、`/api/ota/slots` 均 200。
- `/api/ota/reboot` 的判据改为"内存 `g_ota.st == OTA_READY` **或** `mcuboot_swap_type() != NONE`"，
  避免进程重启后 flash 上仍有 pending 却被 409 拒绝。

**仍未闭合（硬件为主）**：背光 IO18 不出光（屏幕看不到 UI）、触摸 `cst8xx chip id=-5`（I2C NACK）、
IO45 物理按键未按过、`rst=other/rstc=11` 复位真因未定。


## 13.8 第二轮验收（2026-11-24，按键修复 + 云通道 + 掉电/重连）

### 13.8.1 按键 IO45 / IO14 不可用（已修）

根因两条，互相独立：
- **IO45**：`key_rgb48_down()/key_rgb48_up()` 里有一层 `if (!led_ctrl_key_enabled()) return;`。
  `led_ctrl_key_disable()` 是面板初始化后为压掉"RST 上拉被误判成按键"而加的，它在 main 里
  无条件调用 → IO45 的按键回调永久短路。
- **IO14**：`keys_init()/keys_poll()` 用 `n = CONFIG_KHARON_LCD_KEYS ? 4 : 1`，而 prj.conf:78
  是 `=n` → 只轮询 0 号键（IO45），IO14/IO19/IO20 从未 arm。

修法（`src/main.c`）：
- IO45 去掉 `led_ctrl_key_enabled()` 门；`led_ctrl` 自己那份 sw0 轮询继续永久让位
  （一个键只能有一个 owner，否则一次按下被两边各 toggle 一次 = 等于没按）。
- 新增 `keys_count()`：**IO45 + IO14 常驻**，只有 IO19/IO20（原生 USB D-/D+）受
  `CONFIG_KHARON_LCD_KEYS` 门控。日志改为 `keys armed: 2/4 (IO45+IO14 always, IO19/IO20=off)`。
- IO45 松开回调改成空实现：overlay 里 `mipi_dbi` **没有** `reset-gpios`（复位走 ST7789 的
  `SWRESET`），IO45 不碰复位，松手再刷一遍屏只会闪一下。

### 13.8.2 云 OTA 通道（首次真正跑通）

此前一直"看起来没测过"的实锤：`ota_cloud.c` 的 worker 第一道门是 `if (!g_token_ok) continue;`，
token 没进 NVS → 一次请求都不发、连失败日志都没有。现场 `portal ostat` 长期是
`last_check:0, token:false, fail:0`。

本轮补齐凭证后全链路（`s3-0001`，hub `120.76.230.17:8443`）：

| 阶段 | 证据 |
|---|---|
| token 注入 | 从 VPS sqlite 只读取出 48 B token → `portal otoken <hex>`（不回显）→ `ostat` `token:true` |
| check | `portal ocheck` → `cloud check done (idle / cmd / upgraded)`；`last_check` 有值、`fail:0` |
| OFFER | `ota_offer.py`（HMAC `ver|size|sha256|nonce|force`，nonce 由 VPS 单调计数器发）→ `st=gate ver=165 total=1366884` |
| 下载 | TLS1.2 + 内嵌 CA + `X-Dev-Token`，`/fw/fw-165.signed.bin` 流式写 slot1：`cloud ota ready: ver=165 size=1366884 total=68743ms 19KB/s resumed=0` |
| 校验 | `expected-sha256 MATCH`（054a1b10…） + `whole-sha256 MATCH (1366884 bytes)` |
| 装槽 | `arm_upgrade: slot1 pending, ver=165 nonce=1795010370 (PERMANENT)` |
| 重启切槽 | `--reboot 1` → 自动重启 → `slot0=0.0.165 / slot1=0.0.0 / confirmed=true / swap=1(NONE)` |

顺带纠正：LAN 推包（`POST /ota`）的 nonce 必须大于上一次（含云端发过的 nonce），
否则 403；本轮云 offer 用了 1795010370，之后 LAN 推包得从它往上取。

### 13.8.3 断网自动重连（新增确定性注入点）

`portal drop` 走的是"用户主动断开"（`reason=2(User request)`，抑制重连），测不到自动重连。
新增 `portal drop hard` → `portal_disconnect_simulated()`：只是不置 `g_user_disconnect`，
其余照常，于是掉线事件进入运行期重连分支。

实测证据（`com11-rconn.log`）：
```
STA disconnect injected (runtime reconnect allowed)
disconnected "Power" reason=2(User request) rc=0(none) sc=0 rssi=-19 held=23s
runtime reconnect 1/10, retry in 3000 ms
runtime reconnect attempt 1/10
connecting to "Power" ...
STA got IP: 10.115.126.238 (boot -> ip = 34474 ms)
```
LED 同步掉到 `state=0`（红）再回 `state=2`（绿），下一次心跳 `reconn=1`。

### 13.8.4 OTA 换槽途中被复位（掉电等价）

`PERMANENT` 模式下 `image_ok=1`，没有自证窗口，回滚保护这一侧靠 mcuboot 的 swap 续做。
做法：LAN 推 v169 到 slot1（`swap=3`），触发重启后在第 0.55 / 0.80 / 1.05 / 1.30 / 1.55 s
连打 5 次硬复位（USB-CDC 的 RTS 脉冲，等效断电），然后放行：

- 复位后 `slot0=0.0.169 / slot1=0.0.168 / confirmed=true / swap=1` → 换槽完成、镜像有效；
- 回读 trailer：slot0 `… 03 | 01 | 01 | 77 c2 95 f3 60 d2 ef 7f`（copy_done / image_ok / magic 齐），
  slot1 全 `FF` → trailer 一致，没有半截状态；
- `crash` 计数不涨（仅复位不算崩溃）。

限制要写清楚：这是"复位打断"而非"真拔电"，且换槽窗口实测 < 1 s，
前两次用 1.2 s / 3.3 s 打的复位都落在换槽结束之后，只有 5 连打那次确定在窗口内。

### 13.8.5 boot.crash=1 的来源 + 复位原因映射修复

- `boot.crash:1` 来自**一次 brownout 复位**：wlog 里那条 `k=4`（异常重启记录）
  `ssid="brownout" hold=51s`，`/api/drops` 的 `abn_boot:1` 与之对应。不是 panic / WDT。
- `rst="other" rstc=11` 是**代码 bug**：`ops.c` 用 `#ifdef ESP_RST_USB` 包住 `case ESP_RST_USB`，
  而枚举常量不是宏 → 条件永远为假，11/12/13/14/15 全被 `default` 吞成 "other"。
  已改成无条件 `case`，修完实测刷机复位显示 `rst=usb rstc=11`。

### 13.8.6 收口后仍缺

- 屏幕：背光 IO18 不出光、CST816S `chip id=-5`（I2C NACK），UI 与触摸仍未被人眼验收
  （心跳常驻 `frames=0 touch=0`）。
- IO19/IO20 亮度键：仍受 `KEYS=n` 门控 = 不可用（打开即原生 USB 控制台掉线）。

### 13.8.7 20 分钟长跑（HTTP 采样，不占串口）

`boot=57` 这一次连续跑 **19 分 34 秒**（样本 40 条，30 s 间隔，`.work/longrun.txt`）：

- 40/40 采样全部 `state=connected`、`netcheck=200`、`reconn=0`、`crash=1`（不涨）；
- `rssi` 在 −19 ~ −29 dBm 区间波动，无一次掉线；
- uptime 单调 15 s → 1189 s，`boot` 计数全程不变；
- 采样结束后 `kernel heap`：`free: 32000 / allocated: 25144 / max. allocated: 25928`
  → 与心跳里的 `heap=32000` 一致，20 分钟没有泄漏趋势（max 与当前只差 784 B 的峰值抖动）。

注意一个现象：**打开 COM11 抓串口这个动作本身会把板子复位**（`boot` 57 → 58 就是这么来的，
`rst=usb`，`crash` 不涨）。所以"串口一开就重启"是 USB-Serial/JTAG 重枚举，不是固件崩。

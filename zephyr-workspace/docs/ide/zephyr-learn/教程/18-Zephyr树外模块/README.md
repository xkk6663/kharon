# 18 · Zephyr 树外模块（module）

> **现状（2026-11-26 现场数）**：`west list` 声明 **70** 个项目，磁盘上落盘 **28**（`zephyr` 本体 + 27 个模块），未拉 **42**。
> 其中 19 个是 2026-11-26 补拉的通用模块（"资源储备"），清单、revision、回滚方式见
> [`../../变更记录/模块储备-2026-11-26.md`](../../变更记录/模块储备-2026-11-26.md)。
>
> 本章只讲**树外模块**：每个是什么、解锁什么能力、开关叫什么、在哪一步会咬人。
> 树内的 shell / logging / settings 这类"组件"在 [`12-Zephyr组件.md`](../12-Zephyr组件.md)，不要混。
>
> **路径口径**：本页按 2026-11-26 的现状写（工作区是 `zephyr-workspace/`，`ZEPHYR_BASE=zephyr-workspace/zephyr`）；
> 11-20 之前的章节里出现的 `west/` 是迁移前的位置，按 [`../README.md`](../README.md) 的"旧布局 → 现布局"表替换即可。

![树外模块在构建链里的位置](../assets/module-map.svg)

---

## 0. 先分清四个"像模块的东西"

| 你看到的东西 | 住哪 | 有没有 `zephyr/module.yml` | 谁负责开关 |
|---|---|---|---|
| 树内子系统 / 库 | `zephyr/subsys`、`zephyr/lib`、`zephyr/drivers` | 没有 | 树内 Kconfig，例：`CONFIG_SHELL`、`CONFIG_FILE_SYSTEM` |
| **树外模块** | `zephyr-workspace/modules/**`（`bootloader/mcuboot` 在 `bootloader/`） | **有** | 一半在树内 `zephyr/modules/<名>/Kconfig`，一半在模块自带 `zephyr/Kconfig` |
| 自研模块 | `kharon-boards/`、`elab-app-common/` | 有 | 本仓自己写，`kharon deps --check` 只读校验 |
| 手放目录 | 以前是 `modules/lib/gui/lvgl`（2026-11-26 已清零） | 有文件，但**没有 `.git`** | west 认不到 → CMake 不会挂它 |

判据一句话：**有 `zephyr/module.yml`、并且 `west list` 认得到，才算一个模块**。只把源码目录拷进去，构建链那一步不会接上。

判据二：**开关常常不在模块里**。很多模块（littlefs / fatfs / mbedtls / cmsis-nn / openthread …）自带的 `zephyr/` 下只有 `module.yml`，真正的 `CONFIG_*` 写在 Zephyr 树的 `zephyr/modules/<名>/Kconfig`，或者更老的 `zephyr/subsys/fs/Kconfig.fatfs` 这类"历史遗留位置"里。查不到符号时，先按名字去树里搜，而不是怀疑模块没拉下来。

---

## 1. 模块从哪来：四种来源

| 来源 | 例子 | 特点 |
|---|---|---|
| **west 项目**（`zephyr/west.yml` 里列了 70 个） | 本章 27 个全部来自这里 | 有钉死的 revision，`west update <名>` 可复现；`kharon bootstrap --pinned` 只装其中 6 个 |
| **Zephyr 树内 `modules/`** | `zephyr/modules/cmsis-dsp/Kconfig` | 只是"开关的门面"，代码在树外模块里 |
| **本仓自研** | `kharon-boards/`（板级）、`elab-app-common/`（应用公共层） | 自己维护，进主仓 git，不跟上游漂 |
| **手放副本**（本仓已清零） | 曾以 `lvgl` 为例：拷进来一堆源码、没有 `.git` | `west list` 里虽然有 path，但 west 更新/校验都会跳过它；2026-11-26 已换成 west 仓 |

---

## 2. 全景表：现在盘上有谁

> 开关列写的是**你要写进 `prj.conf` 的那个符号**；"树内 Kconfig"表示这个符号不在模块仓里。
> 体积是 2026-11-26 实测的目录占用（含 `.git`）。

| 能力组 | 项目 | 落点 | 开关 | 一句话 | 体积 |
|---|---|---|---|---|---|
| 本体 | `zephyr` | `zephyr/` | —（不是模块） | 上游主树，drivers/subsys/lib 都在这 | — |
| 芯片 HAL | `hal_espressif` | `modules/hal/espressif` | 无（SoC 选中） | ESP32 全家族 HAL + Wi-Fi/BLE 二进制 blob | — |
| 芯片 HAL | `hal_stm32` | `modules/hal/stm32` | 无（SoC 选中） | STM32Cube HAL/LL + `dts/st/` 引脚库 | 稀疏 F1/F4 |
| 内核支撑 | `cmsis_6` | `modules/hal/cmsis_6` | 无（`HAS_CMSIS_CORE`） | Cortex-M 的 `core_cm*.h` | 796 文件 |
| 运行时 | `picolibc` | `modules/lib/picolibc` | `CONFIG_PICOLIBC` | 替换 newlib 的轻量 libc | 175 MB |
| AMP | `libmetal` | `modules/hal/libmetal` | `CONFIG_LIBMETAL` | 跨核共享内存/中断抽象 | 0.8 MB |
| AMP | `open-amp` | `modules/lib/open-amp` | `CONFIG_OPENAMP` | rpmsg/remoteproc 双核通信 | 2.4 MB |
| 加密 | `mbedtls` | `modules/crypto/mbedtls` | `CONFIG_MBEDTLS` | TLS/X.509 | 完整仓 |
| 加密 | `tf-psa-crypto` | `modules/crypto/tf-psa-crypto` | `CONFIG_PSA_CRYPTO` | PSA Crypto 统一 API | 完整仓 |
| 加密 | `tf-psa-crypto-drivers` | `modules/crypto/tf-psa-crypto-drivers` | `CONFIG_TF_PSA_CRYPTO_DRIVER_CONFIG` | 硬件加速按 PSA 驱动接入 | 2.3 MB |
| 启动 | `mcuboot` | `bootloader/mcuboot` | `CONFIG_BOOTLOADER_MCUBOOT` | 双槽 bootloader + imgtool | 完整仓 |
| 存储 | `littlefs` | `modules/fs/littlefs` | `CONFIG_FILE_SYSTEM_LITTLEFS` | 掉电安全的日志型文件系统 | 4.2 MB |
| 存储 | `fatfs` | `modules/fs/fatfs` | `CONFIG_FAT_FILESYSTEM_ELM` | 和 PC/SD 卡交换 FAT 文件 | 3.2 MB |
| 存储 | `dhara` | `modules/lib/dhara` | `CONFIG_DISK_DRIVER_FTL` | 裸 NAND 的 FTL（坏块/磨损） | 0.5 MB |
| 图形 | `lvgl` | `modules/lib/gui/lvgl` | `CONFIG_LVGL` | 屏幕 UI 控件/动画/字体（9.6.0，浅克隆） | 290 MB |
| 算法 | `cmsis-dsp` | `modules/lib/cmsis-dsp` | `CONFIG_CMSIS_DSP` | FIR/FFT/矩阵/统计 | 295 MB |
| 算法 | `cmsis-nn` | `modules/lib/cmsis-nn` | `CONFIG_CMSIS_NN` | 卷积/池化/激活（仅 Cortex-M） | 45 MB |
| 音频 | `liblc3` | `modules/lib/liblc3` | `CONFIG_LIBLC3` | LC3 编解码（LE Audio） | 5.0 MB |
| 音频 | `libsbc` | `modules/lib/libsbc` | `CONFIG_LIBSBC` | SBC 编解码（经典蓝牙） | 0.6 MB |
| 序列化 | `nanopb` | `modules/lib/nanopb` | `CONFIG_NANOPB` | protobuf 的 C 实现 + 生成器 | 8 MB |
| 序列化 | `zcbor` | `modules/lib/zcbor` | `CONFIG_ZCBOR` | CBOR/COSE 编解码 | 3.6 MB |
| 安全协议 | `uoscore-uedhoc` | `modules/lib/uoscore-uedhoc` | `CONFIG_UOSCORE` / `CONFIG_UEDHOC` | CoAP 端到端加密 + 轻量密钥交换 | 5.2 MB |
| 网络 | `openthread` | `modules/lib/openthread` | `CONFIG_OPENTHREAD` | Thread（802.15.4 mesh） | 136 MB |
| 网络 | `hostap` | `modules/lib/hostap` | `CONFIG_WIFI_NM_WPA_SUPPLICANT` | wpa_supplicant（原生 Wi-Fi 驱动用） | 65 MB |
| 网络 | `libmctp` | `modules/lib/libmctp` | `CONFIG_MCTP` | MCTP（板级管理总线） | 0.8 MB |
| 调试 | `segger` | `modules/debug/segger` | `CONFIG_USE_SEGGER_RTT` | RTT 日志 + SystemView trace | 小 |
| 调试 | `mipi-sys-t` | `modules/debug/mipi-sys-t` | `CONFIG_LOG_MIPI_SYST_ENABLE` | 结构化二进制日志格式 | 1.9 MB |
| 调试 | `percepio` | `modules/debug/percepio` | `CONFIG_TRACING` + `CONFIG_PERCEPIO_TRACERECORDER` | Tracealyzer 调度可视化 | 3.1 MB |

**总共 28 行、27 个模块**（加 `zephyr` 本体）。19 个 2026-11-26 新拉的是：littlefs / fatfs / dhara / cmsis-dsp / cmsis-nn / liblc3 / libsbc / nanopb / zcbor / tf-psa-crypto-drivers / mipi-sys-t / percepio / hostap / openthread / uoscore-uedhoc / libmctp / libmetal / open-amp / picolibc。

---

## 3. 加一个模块：五步，一步都不能跳

```powershell
# ① 拉：只点项目名，别跑全量 west update（会把 hal_espressif 冲回上游，丢 S31）
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace
west update littlefs

# ② 看它是不是真模块
Get-Content .\modules\fs\littlefs\zephyr\module.yml

# ③ 找开关：模块自带的 zephyr/Kconfig 没有，就去树内搜
Select-String -Path .\zephyr\modules\*\Kconfig* -Pattern 'config FILE_SYSTEM_LITTLEFS'

# ④ 写进 prj.conf（只写符号，别猜前缀）
#    CONFIG_FILE_SYSTEM=y
#    CONFIG_FILE_SYSTEM_LITTLEFS=y

# ⑤ 编一次，看的是链接期而不是 configure 期
west build -p always -b <board> <app>
```

第 ⑤ 步为什么必须有：模块的 Kconfig 只决定"代码在不在"，写错符号时 configure 照样成功，**链接期**才报 `undefined reference to __device_dts_ord_NN` 或某个 `xxx_*` 函数。这条在 [`../参考/项目架构与依赖树.md`](../../参考/项目架构与依赖树.md) §5 有原始案例。

---

## 4. 删掉 / 回滚一个模块

```powershell
# 单个：删目录即可，重新 west update <名> 会按 manifest 的 revision 复原
Remove-Item -Recurse -Force .\modules\lib\picolibc
```

- 删之前先确认没有 `prj.conf` 还开着它的符号，否则下一次构建会报"符号不存在"。
- `kharon bootstrap --pinned` 只校验 6 个钉版本模块（`hal_espressif`/`hal_stm32`/`cmsis_6`/`mbedtls`/`tf-psa-crypto`/`mcuboot`），删掉储备模块不影响它。

---

## 5. 自查（全部只读）

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

# 声明了多少、落了几个
$d = @(west list -f "{name}|{path}" | Where-Object { $_ -match '\|' })
"声明 {0} / 落盘 {1}" -f $d.Count, (@($d | Where-Object { Test-Path (($_ -split '\|')[1]) }).Count)

# 哪些第三方树算模块（有 module.yml 才算）
Get-ChildItem modules -Recurse -Depth 4 -Filter module.yml -File |
  ForEach-Object { $_.FullName.Replace("$PWD\", '') }

# 某个符号到底在哪定义（查开关最实用的一条）
Select-String -Path .\zephyr\modules\*\Kconfig* -Pattern 'config <符号>'
```

---

## 6. 分册

| 页面 | 讲什么 | 覆盖的模块 |
|---|---|---|
| [`18.1-芯片HAL与运行时.md`](18.1-芯片HAL与运行时.md) | 没有它们连 main 都编不出来 | hal_espressif、hal_stm32、cmsis_6、picolibc、libmetal、open-amp |
| [`18.2-加密与启动.md`](18.2-加密与启动.md) | TLS / PSA / 双槽启动 | mbedtls、tf-psa-crypto、tf-psa-crypto-drivers、mcuboot |
| [`18.3-存储与图形.md`](18.3-存储与图形.md) | 要"文件"、要"屏幕"时 | littlefs、fatfs、dhara、lvgl |
| [`18.4-算法音频与序列化.md`](18.4-算法音频与序列化.md) | 信号处理、编解码、打包 | cmsis-dsp、cmsis-nn、liblc3、libsbc、nanopb、zcbor |
| [`18.5-网络调试与trace.md`](18.5-网络调试与trace.md) | 组网、加密传输、看时序 | hostap、openthread、uoscore-uedhoc、libmctp、segger、mipi-sys-t、percepio |

没拉的 42 个按用途分组列在 `18.1` 最后一节（厂商 HAL 27、TEE 4、工具/仿真 3、无线厂商 4、其它 4），**知道它们存在、什么时候才需要**就够了。

---

## 7. 与其它文档的关系

| 想知道 | 看 |
|---|---|
| 模块在整棵树里的位置、70 声明的原始盘点 | [`../参考/项目架构与依赖树.md`](../../参考/项目架构与依赖树.md) §7 |
| 树内组件（shell/logging/settings）怎么用 | [`12-Zephyr组件.md`](../12-Zephyr组件.md) |
| OTA 换槽用了 mcuboot 哪些开关 | [`17-Zephyr无线能力/17.7-Flash布局与mcuboot换槽.md`](../17-Zephyr无线能力/17.7-Flash布局与mcuboot换槽.md) |
| 换芯片时要补哪些 HAL/头文件 | [`15-Zephyr跨芯片/`](../15-Zephyr跨芯片/README.md) |
| 2026-11-26 这 19 个是怎么拉的、怎么回滚 | [`../变更记录/模块储备-2026-11-26.md`](../../变更记录/模块储备-2026-11-26.md) |

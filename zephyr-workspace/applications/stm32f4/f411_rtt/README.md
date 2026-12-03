# f411_rtt · STM32F411 单线 USB OTA / DFU 台架

> **一句话**：一块 blackpill（STM32F411CE），**只插一根 USB 线**就能完成
> 「改代码 → 烧录 → 看日志 → 敲命令 → 崩溃取证」。
> 目标是对标 nRF 那套 *bootloader + serial recovery*，但链路换成 **MCUboot + USB CDC + raw 协议**。

| 项 | 当前值 |
|---|---|
| 应用版本 | **1.3.2**（`VERSION` 文件是唯一来源） |
| OTA 模式 | MCUboot **单槽 overwrite**（`SB_CONFIG_MCUBOOT_MODE_SINGLE_APP=y`），无回滚 |
| 签名 | ECDSA **P-256**（默认 demo 键，出货必须换） |
| 分区 | `boot 128 KB @0x0` + `slot0 384 KB @0x20000` |
| USB 身份 | boot `2fe3:0004`（"F411 MCUboot CDC"）／ app `2fe3:0005`（"F411 app console"） |
| 当前板子上跑的 | **出货档**（无 8 s 窗口、fatal 自恢复），`v1.3.2` |
| 验收 | AC-0 ~ AC-9 全部实机 PASS，见 `docs/zephyr/20-F411-USB单线闭环-交接与验收.md` |

---

## 1. 这是什么、解决什么问题

传统 STM32 的开发循环是两条线：**DAP 烧录** + **UART 看日志**。这块板子上没有板载 UART-USB，
所以过去只能用 RTT（走 SWD 读 RAM）看日志 —— 探针一拔就什么都看不见。

这个工程把三件事搬到了板载 USB 上：

| 能力 | 通道 | 说明 |
|---|---|---|
| **烧录 / 升级** | `2fe3:0004`（MCUboot serial recovery，CDC-ACM） | 主机用 mcumgr/SMP 帧（**raw 二进制协议**）把签名镜像写进 `slot0` |
| **日志 + shell** | `2fe3:0005`（应用自己的 CDC console） | `printk` / `LOG_*` / shell 全走 USB，不需要第二条线 |
| **进 recovery 的入口** | ① `dfu` 命令 ② **1200 bps touch** ③ KEY(PA0) + 台架档窗口 | 前两条是纯软件入口，和 nRF 的 buttonless DFU / nRF5 SDK 的 1200-bps touch 一一对应 |

RTT 仍然保留，但**只用于崩溃现场**：fatal 之后 usbd 线程已死，CDC 一个字节都发不出去，
只有"写 RAM、主机用 SWD 读"的 RTT 拿得到证据（详见 §10）。

---

## 2. 硬件与接线

| 项 | 要求 |
|---|---|
| 板子 | STM32F411CE "blackpill"（`blackpill_f411ce`），512 KB flash / 128 KB RAM |
| 板载 USB | **必须插**（唯一的数据与日志通道；很多 C 线只有电源，先换线再怀疑固件） |
| 调试器 | CMSIS-DAP（`USB\VID_0D28&PID_0204`），**可选**：只在"烧 bootloader"和"读 RTT 崩溃现场"时用 |
| 串口禁忌 | `COM9` 属于 ESP32 esp-claw 日志，**不要占用** |
| COM 号 | **一律按 VID/PID 扫，不要写死**：boot `2fe3:0004`、app `2fe3:0005`；每次重新枚举都可能换号 |
| 1200 bps touch | 不需要额外硬件，主机把口打开在 1200 bps 再关掉即可 |

---

## 3. 软件结构（三层）

```
┌───────────────────────────────────────────────────────────┐
│ slot0 @0x20000 (384 KB)   应用 f411_rtt                    │
│  ├ cdc_acm_uart0 = console + shell   (USB 2fe3:0005)       │
│  ├ shell: info / stat / led / reset / dfu / kernel ...     │
│  ├ 1200-bps touch 检测（usbd msg 回调 + uart_config_get）   │
│  └ 写 retained boot mode → sys_reboot                      │
├───────────────────────────────────────────────────────────┤
│ boot @0x0 (128 KB)  MCUboot + serial recovery              │
│  ├ 启动时 bootmode_check()，命中就清标志、进 recovery       │
│  ├ recovery 只开一个 CDC（USB 2fe3:0004），raw 协议          │
│  └ 台架档额外开 8 s 等待窗口（出货档没有）                  │
├───────────────────────────────────────────────────────────┤
│ retained RAM 0x2001FFC0..0x2001FFFF (64 B)                 │
│  prefix 04 fa + data(1 B boot mode) + CRC8；两侧 overlay 必须逐字一致 │
└───────────────────────────────────────────────────────────┘
```

要点：

- **console 与 recovery 不能共用同一个 CDC 实例**，所以两侧 VID/PID 故意分开（`0005` / `0004`）。
  主机靠"哪个 PID 在"判断板子当前在应用还是 bootloader。
- **boot mode 走 retained RAM**：`sram0` 从 `0x20000000 0x20000` 缩到 `0x1FFC0`，
  挖出 64 B 给 `zephyr,retention`；应用写、bootloader 读并清零，跨复位有效、断电失效。
- **`retention_clear()` 会把 64 B 整段写 0**（`subsys/retention/retention.c:364`），
  所以"成功进过 recovery 之后"读 `devmem 0x2001ffc0` 也是全 0 —— **不能用它判断 `dfu` 有没有跑过**。

---

## 4. 分区与"为什么不是双槽"

| 分区 | 起止 | 大小 |
|---|---|---|
| `boot_partition` | `0x0` | 128 KB |
| `slot0_partition` | `0x20000` | 384 KB |

双槽做不出来，**是算术问题不是配置问题**：MCUboot swap 要求每槽 ≥ 2 个擦除扇区
（镜像区 + trailer 区不能重叠）。这块 F411 从 `0x20000` 起每扇区 **128 KB**，
两个 256 KB 槽 + 48 KB boot = 560 KB > 512 KB。强行每槽 128 KB 时，上传收尾的
`erase_range(status_sector)` 会把整槽擦掉（写完 64 B 读回 `00000000`）。
所以这里选 **单槽 overwrite**：升级包直接覆盖 `slot0`，**没有回滚**，`slot0` 半包时
bootloader 校验不过会停在 recovery，正好从 USB 重灌。

签名用 **ECDSA P-256**：`SB_CONFIG_BOOT_SIGNATURE_KEY_FILE` 默认指向 MCUboot 自带的
`root-ec-p256.pem` —— **这是 demo 键，仓库里人人可见**。出货前必须换成自己的密钥，
且私钥不进仓库。

---

## 5. 文件地图

| 文件 | 职责 |
|---|---|
| `CMakeLists.txt` | 把 `VERSION` 里的版本变成 `FW_VERSION` 宏（横幅、`app version`、镜像头三处同源） |
| `VERSION` | **版本号唯一来源**（改 `PATCHLEVEL` 就是升版本，别去翻 `main.c`） |
| `prj.conf` | 应用配置：CDC console/shell、VID/PID、`UART_LINE_CTRL`、`UART_USE_RUNTIME_CONFIGURE`（1200 touch 需要）、retention 三件套、`KERNEL_SHELL_PANIC_CMD`、RTT 后端 `MODE_OVERWRITE` |
| `prj_ship.conf` | **只有出货档才加**的覆盖：`CONFIG_RESET_ON_FATAL_ERROR=y`（否则崩了会挂在 `arch_system_halt`） |
| `sysbuild.conf` | MCUboot + 单槽 + ECDSA P-256（sysbuild 级，不下发给镜像） |
| `boards/blackpill_f411ce.overlay` | **应用侧**：console/shell-uart = `&cdc_acm_uart0`、`cdc_acm_uart0` 节点、分区副本、`sram@2001ffc0` + `chosen zephyr,boot-mode` |
| `sysbuild/mcuboot.conf` | **boot 侧**配置：raw 协议、`MAX_RECEIVE_SIZE=1024`、retention/boot-mode 四条、允许的厂商串等 |
| `sysbuild/mcuboot.overlay` | **boot 侧** overlay：`code-partition`、同一套分区、`mcuboot-button0`(PA0)、`cdc_acm_uart0`、`sram@2001ffc0`（**必须与应用侧逐字一致**） |
| `sysbuild/mcuboot_bench.conf` | 台架档：`CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y` + `TIMEOUT=8000` |
| `src/main.c` | 心跳/呼吸线程、`info`/`stat`/`led`/`reset`/`dfu` 命令、1200-bps touch 回调与注册、启动横幅 |

> 两个 overlay 里的 `sram@2001ffc0` 段和分区表必须**逐字一致**，改一处就要两处一起改，
> 否则 `dfu` 受理了但 bootloader 读不到（现象：复位后又回到 `0005`）。

---

## 6. 构建

### 6.0 每个新 shell 都要设的环境变量

```powershell
$env:ZEPHYR_TOOLCHAIN_VARIANT="zephyr"
$env:ZEPHYR_SDK_INSTALL_DIR="C:\Users\xiao1\zephyr-sdk-1.0.1"
$env:ZEPHYR_BASE="C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\zephyr"
$env:EXTRA_ZEPHYR_MODULES="C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\kharon-boards;C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\elab-app-common"
Set-Location "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace"   # west 必须在 topdir 下跑
```

`west build` 的源码路径要写 `applications\stm32f4\f411_rtt`（相对 topdir），
换成绝对路径或别的 cwd 会报 `source directory does not exist`。

### 6.1 台架档（带 8 s recovery 窗口，调试用这个）

```powershell
$mc="C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\applications\stm32f4\f411_rtt\sysbuild\mcuboot.conf"
$bn="C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\applications\stm32f4\f411_rtt\sysbuild\mcuboot_bench.conf"
& "C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\west.exe" build -p always `
  -d build\stm32f4\f411_rtt\usbcdc_touch_bench -b blackpill_f411ce applications\stm32f4\f411_rtt `
  --sysbuild -- "-Dmcuboot_EXTRA_CONF_FILE=$mc;$bn"
```

### 6.2 出货档（无窗口 + fatal 自恢复）

```powershell
& "...\west.exe" build -p always -d build\stm32f4\f411_rtt\usbcdc -b blackpill_f411ce `
  applications\stm32f4\f411_rtt --sysbuild -- "-Dmcuboot_EXTRA_CONF_FILE=$mc" "-DEXTRA_CONF_FILE=prj_ship.conf"
```

### 6.3 产物与"数字对不上就是没生效"

```text
build\stm32f4\f411_rtt\<档>\mcuboot\zephyr\zephyr.hex            ← bootloader
build\stm32f4\f411_rtt\<档>\f411_rtt\zephyr\zephyr.signed.hex    ← 应用（已签名+带头）
build\stm32f4\f411_rtt\<档>\f411_rtt\zephyr\zephyr.signed.bin    ← 串口/SMP 灌包用这个
```

| 判据 | 台架档（1.3.2） | 出货档（1.3.2） |
|---|---|---|
| boot FLASH | **79,304 B / 128 KB = 60.50%** | **79,176 B / 60.41%**（少的就是窗口代码） |
| boot RAM | 31,176 B / **131,008 B** = 23.80% | 同左 |
| `RetainedMem` 段 | **0 B / 64 B，必须在** | 同左（`sram0` 真被挖走 64 B 的证据） |
| app `zephyr.signed.bin` | 119,463 B | 119,460 B |
| 镜像头版本 | `1/3/2`（offset 20） | 同左 |

- RAM **Region Size = 131,008**（= 131,072 − 64）；还是 131,072 说明 `&sram0` 没改到。
- 没有 `RetainedMem` 行 → overlay 没被采纳，多半是 `-Dmcuboot_EXTRA_CONF_FILE` 传了**单个文件**把
  sysbuild 注入的 `mcuboot.conf` 顶掉了。**必须传列表**（`"<mcuboot.conf>;<bench.conf>"`）。

### 6.4 构建时的三个坑

| 现象 | 真因 | 处理 |
|---|---|---|
| `cc1.exe: out of memory` / `kconfig.py MemoryError` | 宿主机提交内存打满（不是代码错） | `$env:CMAKE_BUILD_PARALLEL_LEVEL="2..4"`；16 核机器也别开满 |
| `west build` **退出码 1**，但产物都在 | 观察到的误报（1.3.1/1.3.2 两次都出现），不是编译失败 | **以产物为准**：`zephyr.signed.bin` mtime 是新的、`nm` 能查到新符号就算成功；真失败会带 `FAILED:` |
| 构建到一半进程被杀（exit −1 / 4294967295） | 同上，内存 | 重跑一次 `west build -d <同一目录>` 续编即可，不用 `-p always` |

---

## 7. 烧录

### 7.1 有探针：openocd 一次烧 boot + 应用（唯一能改 bootloader 的方式）

```powershell
& "C:\xpack-openocd-0.12.0-7\bin\openocd.exe" -f tools\openocd\stm32f4-dap.cfg `
  -c "program {build\stm32f4\f411_rtt\usbcdc\mcuboot\zephyr\zephyr.hex} verify" `
  -c "program {build\stm32f4\f411_rtt\usbcdc\f411_rtt\zephyr\zephyr.signed.hex} verify" `
  -c "reset halt" -c "reset run" -c exit
```

- **`-c` 在 `init` 之前属 config 阶段**，直接写 `reset` 会报 `invalid command name "reset"`。
- **单独 `reset run` 不一定真复位**（这块 DAP 没接 SRST，实测 uptime 71,870 ms 纹丝不动）。
  必须 `reset halt` 再 `reset run`。出货档没有窗口，不复位就永远进不了 recovery。

### 7.2 一根线：USB serial recovery 灌应用（改不了 bootloader）

```powershell
# 进 recovery（三选一）
#   a) 台架档：按一下 RESET / 拔插 USB，8 s 窗口内主机要接上
#   b) 应用里敲 dfu 命令（写 boot mode + 复位）
#   c) 1200 bps touch：把 0005 打开在 1200 bps 后立刻关闭，一个字节都不写

# 灌包（脚本自带"找口 → list → upload → list → reset"）
python .work\f411_usbcdc_run.py upload --raw `
  --bin build\stm32f4\f411_rtt\usbcdc_touch_bench\f411_rtt\zephyr\zephyr.signed.bin
```

> **serial recovery 只能写 `slot0`（应用），写不了 bootloader。** 想换 boot（比如台架档换成出货档），
> 必须接探针走 §7.1。

### 7.3 三个进 recovery 的入口对照

| 入口 | 触发 | 适用档 | 实测 |
|---|---|---|---|
| `dfu` 命令 | 应用 shell：`bootmode_set()` → 200 ms → `sys_reboot` | 台架 / 出货 | `0005` 消失后 **0.57 s** 出 `0004` |
| **1200 bps touch** | 主机 `open(port, 1200)` 后立刻 `close()` | 台架 / 出货 | **0.6 s** 出 `0004` |
| KEY(PA0) + 窗口 | 按住 PA0 上电/复位；台架档开 8 s 窗口 | 台架（出货无窗口，只能按键） | 烧完 **8.69 s** 出 `0005`（窗口期满） |

1200 touch 的实现（**没有改 zephyr 树一句**）：

- `usbd_cdc_acm.c:592` 收到 `SET_LINE_CODING` 时把 `dwDTERate` 存进 `data->uart_cfg`，并
  `usbd_msg_pub_device(..., USBD_MSG_CDC_ACM_LINE_CODING)`；
- 应用在 `main.c` 用 `usbd_msg_register_cb()` 注册回调，`uart_config_get()` 读回 baud（需要
  `CONFIG_UART_USE_RUNTIME_CONFIGURE=y`，否则不编 `.config_get`），等于 1200 就写 boot mode + 复位；
- 注册必须在设备 enable **之前**（`usbd_msg_register_cb()` 已 enable 会返回 `-EBUSY`，
  `usbd_msg.c:97`），所以用 `SYS_INIT(POST_KERNEL, 60)` 抢在 `cdc_acm_serial` 的 90 前面。

---

## 8. 一根线的工作流（日常就这么用）

```powershell
# 1) 改代码 → 只改 VERSION 里的 PATCHLEVEL 就能让横幅/镜像头一起变
# 2) 构建（台架档）
# 3) 进 recovery（dfu 或 1200 touch，或按 RESET 吃 8 s 窗口）
# 4) 灌包 + 自动复位（脚本一条命令做完 AC-1~AC-6）
python .work\f411_dfu_close_loop.py --bin build\stm32f4\f411_rtt\<档>\f411_rtt\zephyr\zephyr.signed.bin

# 5) 看日志 / 敲命令（应用态 0005）
python .work\f411_app_console_test.py --read 3 --cmd "stat" --cmd "kernel thread list"
```

一键脚本一览：

| 脚本 | 作用 |
|---|---|
| `.work\f411_dfu_close_loop.py` | 烧 → 等 `0005` → `stat` → `dfu` → 等 `0004` → `list` →（可选）灌包，逐项 `PASS/FAIL` |
| `.work\f411_usbcdc_run.py` | 单独操作：`flash` / `list` / `upload` / `reset`（**`--raw` 必带**） |
| `.work\f411_app_console_test.py` | 应用 console 抓日志 + 敲命令 |
| `.work\f411_usb_state.py` | 只读体检（应用/recovery 两种身份、日志、`help`） |
| `.work\ac7_version_close_loop.py` | AC-7 强判据：换版本号 → 灌 → 横幅/版本都变 |
| `.work\touch1200_verify.py` | AC-9：灌包 + 1200 bps touch → 进 recovery |
| `.work\ship_verify.py` / `ship_final.py` | 出货档：无窗口 + fatal 自恢复 + 刚启动横幅 |
| `tools\ota\smp_serial.py` | 协议库（raw 帧构造/解析、seq 配对、首片 8 s 超时） |
| `tools\rtt\rtt_probe.py` | SWD 读 RTT（**不属一根线**，崩溃现场用） |

---

## 9. 控制台与 shell

应用态 console/shell 都绑在 `cdc_acm_uart0`（`2fe3:0005`），**轮询模式**（10 ms 周期）。

| 命令 | 说明 |
|---|---|
| `info` | 板子 / RTT 控制块 / 通道布局 |
| `stat` | 运行时计数、各 RTT 通道余量、uptime、hb 计数 |
| `led breath\|on\|off` | 呼吸灯（PC13 没有 TIMx 通道，软件 PWM，帧 ~1005 µs） |
| `reset` | 软复位 |
| `dfu` | 复位进 MCUboot serial recovery（`2fe3:0004`） |
| `kernel thread list` | 线程表（`hb_tid / breath_tid / usbd / shell_uart / sysworkq / idle`）；**不是** `kernel threads` |
| `kernel panic` | 主动触发 fatal（台架档会停住，出货档会自恢复） |
| `app version` | 打印 `1.3.x` |

`stat` 里 `up[1] : free 0 B` **恒为 0 是正常的**：RTT 后端是 `MODE_OVERWRITE`，缓冲总被 TRIM
保持在满的状态；判断"日志还在刷"要看 `[hb] tick` 有没有在涨。

---

## 10. 日志通道与崩溃现场

| 通道 | 走什么 | 能不能"一根线" |
|---|---|---|
| CDC console `2fe3:0005` | `printk` / `LOG_*` / shell 输入输出 | **能** |
| RTT（`0x20000500` 控制块，up[1] 1024 B） | 同一批日志的镜像 | 不能（要 SWD 读 RAM） |

**崩溃现场只能靠 RTT**，原因是物理的：fatal 之后 usbd 线程已停，`poll_out` 只是往环形缓冲
塞字节，真正发出靠 usbd 线程 → CDC 上**一个字节都读不出来**，但设备仍然枚举着
（"端口在" ≠ "应用活着"）。

为此两侧都开了 `CONFIG_LOG_BACKEND_RTT_MODE_OVERWRITE=y`：满了覆盖最老的，
**最新字节永远在**，主机随时 `rtt_dump` 就能取到，不需要提前排水。

```powershell
# 1) 触发（应用态）
python .work\f411_app_console_test.py --read 1 --cmd "kernel panic"
# 2) 读现场（不需要赶时间）
python .work\rtt_dump.py --addr 0x20000500 --target cortex_m --chan 1
# 3) 收尾（台架档停在 arch_system_halt，必须复位）
& "...\openocd.exe" -f tools\openocd\stm32f4-dap.cfg -c init -c "reset halt" -c "reset run" -c shutdown
```

拿到的原文形如：

```text
[00:00:19.041,000] <err> os: >>> ZEPHYR FATAL ERROR 4: Kernel panic on CPU 0
[00:00:19.043,000] <err> os: Current thread: 0x20000d48 (shell_uart)
[00:00:19.044,000] <err> os: Halting system
```

`pc / lr` 用 `arm-zephyr-eabi-addr2line -f -e <zephyr.elf>` 解；**必须用与烧进去那份同源的 elf**，
重建过就会整体位移（1.3.1 → 1.3.2 之间同一个 panic 点就从 `0x08030306` 移到了 `0x08030294`）。

---

## 11. 实测数据（2026-12-03，全部上板）

| 指标 | 数值 | 备注 |
|---|---|---|
| 整包灌入（raw，512 B/片） | **119,463 B / 16.3 s**，233 片 | 有效 ≈ **7.3 KB/s**；比 base64 时代（75,628 B / 27.9 s，2.7 KB/s）快 2.7 倍 |
| 首片耗时 | **3,736 ms** | `off=0` 会整槽擦 3 个 128 KB 扇区，所以首片超时必须 ≥8 s |
| 管道天花板 | 512 B 固定 **43.4 ms**；拟合 ≈ 6 ms + 0.093 ms/字节 ≈ **10.8 KB/s** | 用不碰 flash 的 `echo` 对照测出来的；再快必须动固件 |
| 960 B/片 | 15.5 s（95 ms/片）反而更慢 | 别靠加大分片提速 |
| boot → 应用（台架档） | **8.69 s** | 就是 8 s 窗口期满 |
| boot → 应用（出货档） | **0.55 s** | 无窗口，`0004` 全程不出现 |
| `dfu` → recovery | **0.57 s** |
| 1200 bps touch → recovery | **0.6 s** |
| `kernel panic` → 自恢复回应用（出货档） | **0.55 s**，uptime 71,870 → 4,560 ms |
| 换版本号重灌（AC-7） | 灌前 `1.3.0` → 灌后 `1.3.1`，9.0 s 回应用 | 横幅 `=== f411_rtt ready: v1.3.1 … ===` |

### 为什么用 raw 而不是 base64

bootloader 侧 `CONFIG_BOOT_SERIAL_RAW_PROTOCOL=y` + `MAX_RECEIVE_SIZE=1024` 后，线上是纯二进制帧，
没有 base64 膨胀；客户端（`tools\ota\smp_serial.py`）按 `nh_seq`（帧头偏移 6）配对回包，
`seq` 每个逻辑请求只加一次（重试复用同一个 seq）。两个当年踩的坑：

- **首片不能 0.5 s 超时**：`off=0` 要整槽擦 3.7 s，旧客户端会在擦除中途放弃并 purge 掉真应答
  → 表现成 30 次首片重试全无应答（111.8 s 失败）。
- **发帧前不要 `reset_input_buffer()`**：会把迟到的真应答一起丢掉；过期应答交给 `expect_seq` 过滤，
  半包交给设备侧 `RAW_PROTOCOL_INPUT_TIMEOUT`（3 s）。

---

## 12. 版本历史

| 版本 | 内容 |
|---|---|
| 1.3.0 | MCUboot 单槽 OTA + serial recovery 走板载 USB（raw 协议）；应用 console/shell 搬到 CDC；`dfu` 软入口；崩溃现场（RTT + `MODE_OVERWRITE`） |
| 1.3.1 | AC-7 强判据：只改 `VERSION`，验证"镜像头 / `list` / 横幅 / `app version`"四处同步变化 |
| 1.3.2 | **1200 bps touch**（nRF 式第三个入口）；出货档重建（无窗口 + `RESET_ON_FATAL_ERROR=y`） |

---

## 13. 排障速查（都是这条线上真踩过的）

| 现象 | 根因 | 处理 |
|---|---|---|
| `dfu` 受理了，但复位后又回到 `0005` | 两侧 retained 地址/属性不一致；或 boot 侧没开 `BOOT_SERIAL_BOOT_MODE` | 对比两份 overlay 的 `sram@2001ffc0` 段是否逐字一致；查 mcuboot `.config` |
| 想用 `devmem 0x2001ffc0` 判断 `dfu` 跑没跑 | **这个判据是错的** | `retention_clear()` 整段写 0，成功之后也是全 0；只看 `0004` 有没有出现 |
| `list` 完全无回包但 `0004` 在 | 客户端没带 `--raw` | 所有 recovery 命令都加 `--raw` |
| 每片都打印 `[align] rsp off=X 覆盖本地 X+512` | 没按 `nh_seq` 配对，读到上一片的回包 | 保留 `_read_raw(expect_seq=...)`；`seq` 一请求一次 |
| 首片卡住、110 s 后放弃 | 首片整槽擦 3.7 s，旧代码只给 0.5 s；还偷偷 purge 真应答 | 首片超时 ≥8 s；发帧前不 purge |
| 速度怎么调都是 10–12 KB/s | CDC 管道天花板（6 ms + 0.093 ms/B） | 别加大分片；要快得动固件（workqueue 优先级 / rx-fifo-size / 批量读） |
| `serial.Serial` 报 `could not open port ''` | USB 已枚举但 usbser 没绑上，`p.device` 是空串 | 找口时要求 `p.device` 非空；枚举到拿到 COM 还要 100–300 ms |
| 应用 `0005` 一直不出现、`0004` 反复出现 | 板子停在 recovery 里循环（`bs_entry` 为真，窗口不会自己关） | 发一条 SMP `reset` 或按 RESET |
| `openocd ... "reset run"` 退出码 0 但板子没重启 | DAP 没接 SRST，目标在跑时 `reset run` 无效（uptime 不变） | 先 `reset halt` 再 `reset run` |
| 1200 touch 不生效 | 没开 `UART_USE_RUNTIME_CONFIGURE`（读不到 baud）；或 msg 回调注册晚于设备 enable（`-EBUSY`） | `nm zephyr.elf` 查 `cdc_acm_config_get` / `usb_touch_init` / `usb_msg_handler` 三者在；SYS_INIT 用 `POST_KERNEL, 60` |
| `kernel panic` 后串口 0 字节、但端口还在 | fatal 后 usbd 线程已死，CDC 发不出 | 这是正常的；现场去读 RTT（§10），别以为命令没生效 |
| `west build` 退出码 1 但产物正常 | 已知误报 | 以产物 mtime + `nm` 符号为准 |

---

## 14. 已知边界（明确没做的）

1. **没有双槽 / 没有回滚**：512 KB 装不下（§4 的算术），单槽 overwrite。
2. **bootloader 不能用一根线更新**：serial recovery 只写 `slot0`；换 boot 必须接探针。
3. **1200 bps touch 是本仓库补的**，Zephyr 的 MCUboot serial recovery 原生没有；
   它只在**应用态**有意义，bootloader 侧不需要这段逻辑。
4. **RTT 不是"一根线"**：它是 SWD 读 RAM。一根线的日志面是 `2fe3:0005`，唯一例外是崩溃现场。
5. **签名是 demo 键**：`root-ec-p256.pem` 在 MCUboot 模块里，出货必须换自己的。
6. **没有断点单步**：在线调试仍要 SWD（这点和 nRF 一样）。
7. **出货档跨复位留档没做**：要"重启后还能看上次崩溃"，得做 retained RAM 记录 + 自定义 fatal hook，
   会和 `sram0` 只剩 64 B 的余量冲突，需要立项再评估。

---

## 15. 验收

完整判据、命令、预期、排障树、回退路径都在
[`docs/zephyr/20-F411-USB单线闭环-交接与验收.md`](../../docs/zephyr/20-F411-USB单线闭环-交接与验收.md)，
设计与实测过程在 [`19-F411-OTA主线-RTT到双槽边界.md`](../../docs/zephyr/19-F411-OTA主线-RTT到双槽边界.md) 的 §12/§13。

| AC | 一句话判据 | 状态 |
|---|---|---|
| AC-0 | 构建 rc=0，`RetainedMem` 行在、RAM Region = 131,008 | PASS |
| AC-1 | 烧完出现 `0005` 且有启动横幅 | PASS |
| AC-2 | 一根线能看 `[hb]` 日志、`stat` 有回包、`kernel thread list` 齐全 | PASS |
| AC-3 | `dfu` 被受理并回包 | PASS |
| AC-4 | 复位后 20 s 内出现 `0004` | PASS（0.57 s） |
| AC-5 | recovery 上 `list` 有镜像、0.5 s 量级回包 | PASS（0.33 s） |
| AC-6 | 整包灌完 `off == len`，15–20 s，hash 一致 | PASS |
| AC-7 | 换版本号后横幅与 `list` 一起变 | PASS（1.3.0→1.3.1） |
| AC-8 | `kernel panic` 现场能从 RTT 取到 FATAL 原文 | PASS |
| AC-9 | 1200 bps touch 后 2 s 内进 `0004` | PASS（0.6 s） |

---

## 16. 约定

- **不改分区表**：`boot 128 K @0x0` + `slot0 384 K @0x20000`，两份 overlay 必须一致。
- **不要给 `-Dmcuboot_EXTRA_CONF_FILE` 传单个文件**（会顶掉 sysbuild 注入的 `mcuboot.conf`）。
- **不要开 `BOOT_SERIAL_INACTIVITY_TIMEOUT`**：台架档每次上电都进窗口，会变成"每 N 秒自动复位"。
- **不要把 COM 号写进任何脚本或文档**，一律按 VID/PID 扫。
- **不要用 RTT 当唯一日志面**（唯一例外：崩溃现场）。
- **改版本只改 `VERSION`**，别在 `main.c` 里再写一遍。

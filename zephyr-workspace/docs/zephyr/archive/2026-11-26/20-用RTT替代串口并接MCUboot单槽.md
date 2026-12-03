# 20 用 RTT 替代串口调试，并接上 MCUboot 单槽（STM32F411 实跑）

> **前置**：[18-现状校准](18-现状校准-2026-11-20.md)（路径 / 命令口径）、第 15 组《换芯片实战-STM32F411》（板子、DAP-Link、`tools\openocd\stm32f4-dap.cfg` 的来源）。
> **本篇实测环境**：Win11 + pwsh 7 + Zephyr 4.5.99 + SDK 1.0.1（`arm-zephyr-eabi`）、`blackpill_f411ce`（512 KB / 128 KB）、DAP-Link + OpenOCD。
>
> 这一篇回答三个问题：**串口被协议栈占走之后，日志往哪打？RTT 在 Zephyr 里到底要写多少代码？“直写不回滚”的 OTA 换成 MCUboot 会变成什么？**
> 三个答案都和“想当然”不一样：RTT 不用写驱动代码（要写的是配置）；真正值钱的不是 RTT 本身，而是它顺带把“命令通道”变成 shell；YMODEM 不要移植，`MCUBOOT_MODE_SINGLE_APP` 就是它的语义等价物。
> 标记 ✅ 的步骤都有**烧进板子 + 读到输出**作为证据；只有配置没有实测的地方，会明写“没做，为什么”。

---

## 1. 为什么把日志从串口搬走

![两条通路：串口走引脚，RTT 走内存](assets/rtt-vs-serial.svg)

三条理由，按“会不会真的挡住你”排序：

1. **引脚会打架。** 这不是假设：本仓库 `applications\stm32f4\f411_modbus\prj.conf` 里就写着“USART1 归 Modbus 之后不能再打日志，否则撞碎 Modbus 帧”。日志通道一旦和协议外设共用一个 USART，就只能在“能调试”和“能通信”之间二选一。
2. **日志和命令抢同一行。** 边跑命令边打日志，回包会被日志切断成半行，脚本没法解析。
3. **串口解析要自己扛状态机。** 行缓冲、超时、读指针回写，全是“看起来简单、出事很难查”的地方。

RTT 给的是**第二条独立通道**：不占引脚，走的是调试器的内存读写。代价也很明确——它绑死“调试器能不能读到运行中的内存”，CMSIS-DAP 上常见做法是停核轮询，这一点后面 §4 会再说。

### 1.1 先说清楚：这次省掉的是哪些活

如果照着“自己写一套 RTT”的思路，固件侧至少有这些工作；换到 Zephyr，它们各自变成了什么：

| 自己写要做的 | Zephyr 里的对应物 | 结果 |
|---|---|---|
| 手改 3 份 `.ld`，把 RAM 尾部切 4 KB 给控制块 | `CONFIG_SEGGER_RTT_SECTION_CUSTOM`（`.rtt_buff_data` 段 + `SORT_KEY aaa`） | **一行配置，不碰链接脚本** |
| `main()` 第一句 `xxxRtt_Init()` | `SYS_INIT(rtt_init, PRE_KERNEL_1, …)` | 内核起来前已初始化，`main` 不用管 |
| 自己写幂等 init（boot 与 APP 共用控制块） | `CONFIG_SEGGER_RTT_INIT_MODE_STRONG_CHECK` | 上游已有该语义 |
| 手写行缓冲 + `Poll()` 轮询 + 读指针回写 | `uart_rtt` 驱动 + shell 自己的线程 | **命令解析整段消失** |
| 手写 `info` / `stat` / `led` 的参数解析 | `SHELL_CMD_REGISTER` | 只写命令体 |

最后一行是关键：**“读指针回写顺序”那个坑在 Zephyr 结构里复现不出来**，因为消费动作不在你的回调里，而在驱动里。

---

## 2. 第 1 步：只开 `rtt-console`（零代码，✅）

### 2.1 先把 segger 模块拉下来

这一步容易漏。`zephyr/west.yml` 里 segger 的 path 是 `modules/debug/segger`、`groups: [debug]`，而本工作区此前只有 `crypto / hal / lib` 三组——**`SEGGER_RTT.c` 全树都不存在**，直接开 `CONFIG_USE_SEGGER_RTT=y` 会在链接阶段报找不到源文件。

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace
west update segger      # 拉到 50892fd
```

> 顺带一个本机坑：用户级 `EXTRA_ZEPHYR_MODULES` 里还留着一条指向已删除的 `elab-wifi-portal`，会让**每条** west 命令都报模块路径不存在。本文所有命令都在会话内覆盖成两个有效模块，没有改动用户级变量：
> `$env:EXTRA_ZEPHYR_MODULES="$ws/kharon-boards;$ws/elab-app-common"`

### 2.2 构建 + 烧录

```powershell
cd applications\stm32f4\f411_breath
west build -p always -b blackpill_f411ce -d $ws\build\stm32f4\f411_breath\rtt . `
  --snippet rtt-console -- "-DEXTRA_CONF_FILE=rtt_console_only.conf"

west flash -d $ws\build\stm32f4\f411_breath\rtt `
  -r openocd --config $ws\tools\openocd\stm32f4-dap.cfg
```

`--snippet rtt-console` 就是 `zephyr/snippets/rtt-console/rtt-console.conf`，内容只有三行：`CONFIG_USE_SEGGER_RTT` + `CONFIG_CONSOLE` + `CONFIG_RTT_CONSOLE`。也就是说，**“把 printk 搬到 RTT”本身是一行命令的事**。

### 2.3 为什么还得多加一个 `rtt_console_only.conf`

![四级台阶](assets/rtt-config-ladder.svg)

`f411_breath` 原本的 console 是 USART1（`prj.conf` 里 `CONFIG_UART_CONSOLE=y`）。而 `uart_console.c` 与 `rtt_console.c` **都会**在 `SYS_INIT` 里调 `__printk_hook_install()`，且 `CONSOLE_INIT_PRIORITY` 在“存在 UART_CONSOLE”时被 Kconfig 定成 60 —— 两个驱动同优先级，谁最后 init 谁赢，**结果由链接顺序决定**。

不关掉就说不清“printk 到底去了哪”。所以这一步的文件只做一件事：

```conf
# applications\stm32f4\f411_breath\rtt_console_only.conf
CONFIG_UART_CONSOLE=n
```

### 2.4 实测

| 项 | 实测值 |
|---|---|
| `_SEGGER_RTT` 符号 | `0x20000410`（`.rtt_buff_data` 从 `0x20000000` 起） |
| 通道布局 | 3 up / 3 down，`up[0] = "Terminal"` 1024 B、`down[0]` **16 B** |
| printk 心跳 | 2 s 一条，读到 |
| 1 kHz 软 PWM 帧 | `frame avg=1005 µs`，与加 RTT 之前一致（max 1024 vs 原 1023） |

最后一行值得单独看：**RTT 输出没有把软 PWM 的节奏撑歪**。这也是“RTT 适合干什么”的边界——它不保证实时，只是这台板上开销小到看不出来。

![RTT 在 RAM 里长什么样](assets/rtt-ram-map.svg)

三个“不看代码就会猜错”的点（图里标了）：

- 通道 0 的容量是**编译期常量**（`SEGGER_RTT_BUFFER_SIZE_UP/DOWN`），`down[0]` 默认 16 B —— 装不下一条命令。这一步先不管，第 3 步要用。
- 控制块在 `.rtt_buff_data` 里被钉在 RAM 起址，**所以“改三份 .ld”在 Zephyr 里不存在**。
- `up[1]` 的缓冲不与控制块相邻（实测 `0x20000C44`），由日志后端自己分配；主机侧只能从描述符里的 `pBuffer` 拿地址，不能按“连续内存”假设。

### 2.5 这一步的边界

**能打印，收不到。** `RTT_CONSOLE` 只接管输出方向的 printk 钩子，没有输入通道。要“问得动”，得换成把 RTT 当串口用。

---

## 3. 第 2 步：把 shell 挂到 RTT（✅）

新建 `applications/stm32f4/f411_rtt`（不改 `f411_breath`，那边留作“最小开启”的对照）。三处改动：

### 3.1 overlay：把 RTT 通道注册成串口

```dts
/* boards/blackpill_f411ce.overlay */
/ {
	rtt0: rtt-uart-0 {
		compatible = "segger,rtt-uart";
		status = "okay";
	};

	chosen {
		zephyr,console     = &rtt0;
		zephyr,shell-uart  = &rtt0;
	};
};
```

`rtt0` 这个 **label** 是硬要求：`drivers/serial/Kconfig.rtt` 用 `dt_nodelabel_enabled_with_compat(rtt0, …)` 判定要不要编 `UART_RTT_0`，少一个字驱动就不进构建，而且不会报错。

### 3.2 prj.conf 里几个非默认值

```conf
CONFIG_USE_SEGGER_RTT=y
CONFIG_UART_RTT=y
CONFIG_SERIAL=y
CONFIG_CONSOLE=y
CONFIG_UART_CONSOLE=y

# 通道 0 的容量是编译期常量：down 默认 16 B，装不下一条命令
CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=1024
CONFIG_SEGGER_RTT_BUFFER_SIZE_DOWN=256

CONFIG_SHELL=y
CONFIG_SHELL_BACKEND_SERIAL=y
```

### 3.3 两个会当场摔跤的坑

| 现象 | 根因 | 处理 |
|---|---|---|
| 首次构建后 `.config` 里 `SHELL_BACKEND_SERIAL_INTERRUPT_DRIVEN=y`，一跑就挂 | `CONFIG_SERIAL_SUPPORT_INTERRUPT` 是“**这份 SoC 有中断型串口驱动**”的总开关（STM32 USART 给了它），shell 后端据此选中断 API；但 `uart_rtt_driver_api` 只实现了 `poll_in/poll_out`，`irq_*` 是空指针 | `CONFIG_SHELL_BACKEND_SERIAL_INTERRUPT_DRIVEN=n`，并配套 `SHELL_ASYNC_API=n` / `UART_ASYNC_API=n` |
| 同一条日志在 `up[0]`、`up[1]` 各出现一次 | `CONFIG_SHELL_LOG_BACKEND` 默认开着，会把日志再抄一份到 shell 输出 | `CONFIG_SHELL_LOG_BACKEND=n` |

第二条不做，`up[0]` 就永远不“干净”——命令回包里夹日志，脚本没法切。

### 3.4 命令就写命令体，不写解析

```c
static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "rtt cb : 0x%08X  %d up / %d down",
		    (unsigned int)(uintptr_t)&_SEGGER_RTT,
		    _SEGGER_RTT.MaxNumUpBuffers, _SEGGER_RTT.MaxNumDownBuffers);
	return 0;
}

SHELL_CMD_ARG_REGISTER(info, NULL, "打印板子/RTT 控制块/通道布局", cmd_info, 1, 0);
```

`&_SEGGER_RTT` 这个符号名与 SEGGER 原版一致，主机侧按符号或按地址都能找到它。

### 3.5 实测

| 项 | 实测值 |
|---|---|
| 尺寸 | FLASH **73908 B**（14.10% / 512 KB）、RAM **15104 B**（11.52% / 128 KB） |
| `.rtt_buff_data` | `0x20000000`..`0x20000560`（1376 B = down 256 + up 1024 + CB 96） |
| 控制块 | `0x20000500`，2 up / 1 down |
| 通道 | `up[0] Terminal 1024`、`up[1] Logger 1024`、`down[0] Terminal 256` |
| 命令回环 | `info` / `stat` 均通（下行写 5 B → 收到回包 + `uart:~$` 提示符） |

`info` 回包原文：

```
board  : blackpill_f411ce/stm32f411xe
kernel : 4.5.99
rtt cb : 0x20000500  2 up / 1 down
  up[0]   Terminal    1024 B
  up[1]   Logger      1024 B
  down[0] Terminal     256 B
```

---

## 4. 主机侧：为什么没用 `pyocd rtt`

`kharon-ide/.deps/venv` 里已经有 pyocd 0.46.1，自带 `rtt` / `rtt-server` 子命令，理论上开箱可用。实际没用它，两个原因：

1. **交互式 stdio 不适合脚本验收。** 它是 stdin→下行、上行→stdout；要“发一条命令、只收这一条回包、再判定”，得跟终端抢控制权。
2. **它没有 STM32F411 的 targets 内置定义**（最接近的是 `stm32f412xe`）。RTT 只需要内存访问，所以用通用 `cortex_m` 目标即可绕开，但这也是个坑位。

于是写了 `tools/rtt/rtt_probe.py`：直接按 SEGGER 控制块布局读写内存，`--send` 写下行、`--all` 分通道收上行。它同时替代了“自己写一个主机 reader”的活。

### 4.1 三个设计点

| 点 | 为什么必须这样 |
|---|---|
| **每次读写前重读 `RdOff` / `WrOff`** | 描述符是固件与主机**共用**的可变状态。缓存下来就会出现“旧 `RdOff` 配新 `WrOff`”——第一版就因此把同一段日志读了 31284 字节。 |
| **剩余空间按“已用”反推** | 环形缓冲里 `RdOff == WrOff` 既是空也是满。`(rd - wr) % size` 会把**空**算成 0 空间，表现是“写入返回 0 字节”。正确做法：`used = (wr - rd) % size`，`free = size - used`。 |
| **先写数据、再提交 `WrOff`** | 与固件侧“先提交读指针再执行回调”是同一条原则；顺序反了就会读到半截数据。 |

这三条不是 Zephyr 特有的，换任何框架都一样——属于“协议本身的坑”，不随平台消失。

---

## 5. 第 3 步：sysbuild + MCUboot 单槽（✅）

### 5.1 三个配置文件的分工

sysbuild 的按镜像配置是官方约定（`<image>.conf` / `<image>.overlay`），三层各管一件事：

| 文件 | 管什么 | 本文取值 |
|---|---|---|
| `sysbuild.conf` | 选哪个 bootloader、哪种模式、什么签名 | `SB_CONFIG_BOOTLOADER_MCUBOOT=y`、`SB_CONFIG_MCUBOOT_MODE_SINGLE_APP=y`、`SB_CONFIG_BOOT_SIGNATURE_TYPE_NONE=y` |
| `sysbuild/mcuboot.conf` | **只作用于 bootloader 镜像** | `CONFIG_SIZE_OPTIMIZATIONS=y`、`LOG=n`、`ASSERT=n` |
| `boards/blackpill_f411ce.overlay` | 应用自己的 DT | 加 `chosen zephyr,code-partition = &slot0_partition`（板级 dts 定义了 slot0，却**没给**这个 chosen） |

第三行是这次最容易漏的一条：少了 `code-partition`，应用会按 `zephyr,flash` 链接到 `0x08000000`，与 bootloader 约定的偏移对不上，表现就是“校验过、跳过去、立刻挂”。

> 顺手纠正一个常见误解：`mcuboot.conf` 里的换槽模式在这棵树上**不生效**（默认值由 sysbuild 自己的 Kconfig 给），详见 [17.7](17-Zephyr无线能力/17.7-Flash布局与mcuboot换槽.md) §2。模式只能在 `sysbuild.conf` 里定。

### 5.2 为什么签名先选 `NONE`

`SINGLE_APPLICATION_SLOT` 的官方说明原文是：应用不能自己把升级包写进 secondary slot，**所有升级都必须走 MCUboot serial recovery**——这正是“YMODEM 直写、不回滚”那条设计的等价物。

签名先选 `NONE`（“No signature; use only hash check”），对应的是原来那两道判据“回读 CRC32 + Reset 向量范围”：

| 判据 | 证明了什么 | 漏掉什么 |
|---|---|---|
| 回读 CRC32 | 字节传对了 | 证明不了“这是个合法镜像” |
| Reset 向量范围 | 入口地址看着像代码 | 证明不了正文没被截断/换过 |
| **MCUboot TLV + SHA256** | 头在、正文散列对得上、长度自洽 | 不防“有人故意做了个合法镜像”（那才需要签名） |

所以这一步不是“换了个工具”，是**同一件事的更强版本**，而且不需要先在板上管一套密钥。

### 5.3 分区与链接（不重排，先让链路成立）

![512 KB Flash 上的五段](assets/f411-flash-map.svg)

| 镜像 | 实测 | 链接地址 |
|---|---|---|
| mcuboot | **21688 B / 32768 B = 66.19%** | `0x08000000`..`0x080054 xx` |
| f411_rtt（signed） | text **73592 B** | `0x08020000` + `0x400`（`CONFIG_ROM_START_OFFSET`） |

sysbuild 产出的是 `zephyr.signed.hex`（自动 imgtool 加 TLV + hash），**不是**裸 hex。烧录按镜像逐个来：

```powershell
west flash -d $sb --domain mcuboot   -r openocd --config $cfg
west flash -d $sb --domain f411_rtt  -r openocd --config $cfg
```

### 5.4 四组验证：把“上传成功 ≠ 升级成功”变成可执行判据

![跳不跳，由 bootloader 决定](assets/boot-verify-gate.svg)

| 用例 | 手段 | 结果 |
|---|---|---|
| 正常启动 | 烧 `zephyr.signed.hex` | 应用跑到，`info` / `stat` 正常，心跳按 1 s 递增 |
| 非法镜像（无 TLV） | 把**未签名**的 `zephyr.hex` 灌进 slot0 | 控制块读出全 `0x00` → 应用未初始化 RTT |
| 非法镜像（结构合法、正文翻一位） | `signed.hex` 在 `0x08021000` 翻 1 bit 后灌入 | 控制块仍是垃圾值 → 应用未起 |
| 恢复 | 重烧合法 signed 镜像 | `uptime 4540 ms / hb 4`，立刻恢复 |

第三行是**关键证据**：向量表与 TLV 头都没动，若它被跳过去，最可能的表现是野向量硬 fault；它没被跳，说明拦在跳转之前，且只可能由 hash 造成。

判据也就落地了：**“应用起没起来”只看 RTT 控制块里有没有 `SEGGER RTT` 魔数**，不看烧录命令返回码，也不看日志里有没有 “complete”。

### 5.5 这一步比原来“更贵”的地方

诚实说三条：

- **boot 区只剩约 10 KB**（21.7 KB 已占 66%）。要加 serial recovery，得再带 UART 驱动 + zcbor + mcumgr 组，这个起点基本加不下，**分区得按 48 KB 重排**。
- **slot0 只剩 54 KB 增长空间**。改双槽的话 slot0/slot1 都得装得下同一个应用，以现在 73.6 KB 的体积算，要么重排分区，要么先砍功能。
- **serial recovery 这次没接，缺的是硬件不是配置**：本机 `System.IO.Ports` 枚举不到任何 COM 口（DAP-Link 没导出 VCP），venv 里也没有 mcumgr 客户端。要真跑“传包升级”，得接 USB-TTL 到 PA9/PA10，或换带 VCP 的探针。

---

## 6. 踩坑速查（按“会浪费多久”排序）

| # | 现象 | 根因 | 处理 |
|---|---|---|---|
| 1 | `west update` 报 `schannel: failed to receive handshake` | 瞬时 TLS 失败（`git ls-remote` 单独测正常） | 重试 |
| 2 | 每条 west 命令都报模块路径不存在 | 用户级 `EXTRA_ZEPHYR_MODULES` 含已删除的 `elab-wifi-portal` | 会话内覆盖为两个有效模块 |
| 3 | printk 不知去了串口还是 RTT | 两个 console 驱动同在 init 优先级 60 抢钩子 | 只留一个（`UART_CONSOLE=n`） |
| 4 | shell 起来后一跳就挂 | `SERIAL_SUPPORT_INTERRUPT` 是 SoC 级总开关，`uart_rtt` 无 irq 实现 | 钉死 `*INTERRUPT_DRIVEN=n` |
| 5 | 日志在 `up[0]`/`up[1]` 重复出现 | `SHELL_LOG_BACKEND` 默认把日志抄进 shell 输出 | `SHELL_LOG_BACKEND=n` |
| 6 | 主机 reader 反复读到同一段日志 | 缓存了描述符，旧 `RdOff` 配新 `WrOff` | 每次读写前重读指针 |
| 7 | 下行写入返回 0 字节 | 环形缓冲 `RdOff==WrOff` 既空又满，`(rd-wr)%size` 把空算成 0 | 按 `used=(wr-rd)%size` 反推 |
| 8 | `-DEXTRA_CONF_FILE=xxx.conf` 被拆成两段 | PowerShell 传参把带 `.` 的 token 拆开 | 用 `-- $a` 数组传参或加引号 |

---

## 7. 自己核对这套东西的三条命令

```powershell
# 1. 控制块在不在、地址是多少（不看代码也能知道）
& "C:\Users\xiao1\zephyr-sdk-1.0.1\gnu\arm-zephyr-eabi\bin\arm-zephyr-eabi-nm.exe" `
  -n "$ws\build\stm32f4\f411_rtt\default\zephyr\zephyr.elf" | Select-String " _SEGGER_RTT$"

# 2. 应用到底链接在哪个地址（有没有落到 slot0）
& "...\arm-zephyr-eabi-objdump.exe" -h "$sb\f411_rtt\zephyr\zephyr.elf" |
  Select-String "\.ARM\.exidx"      # 期望 0802xxxx

# 3. mcuboot 真实编进去的是什么（以 .config 为准，不以你写的 conf 为准）
Select-String -LiteralPath "$sb\mcuboot\zephyr\.config" `
  -Pattern "SINGLE_APPLICATION_SLOT|BOOT_VALIDATE|BOOT_SERIAL|SWAP_USING"
```

判据同 17.7：`.config` 是“编进去的”，`.config.sysbuild` 是“sysbuild 强加的”，`prj.conf` / `mcuboot.conf` 只是“申请”。三者不一致时**以 `.config` 为准**。

---

## 8. 下一步

1. **serial recovery（YMODEM 的等价物）**：按 48 KB 重排分区（boot 48 KB + slot0 464 KB），接 USB-TTL，主机装 mcumgr 客户端，把“传包 → 校验 → 跳转”跑成一条命令。
2. **boot 与 APP 共用同一块控制块**：两镜像的 `SEGGER_RTT_*` 配置必须完全对齐，否则块内偏移不同，主机读到错位布局。
3. **双槽评估**：等 `slot0` 体积真的逼近 128 KB 再谈；现在改双槽只会换来“装不下”。

> 本章的验收原始记录见 [19-RTT落地与MCUboot单槽](19-RTT落地与MCUboot单槽-2026-11-26.md)（含每一步的完整输出与尺寸表）。

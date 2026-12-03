# 21 接上 serial recovery：分区重排、自写 SMP 客户端、boot 与 APP 共用一块 RTT 控制块

> **前置**
>
> ：
>
> [20 - 用 RTT 替代串口并接 MCUboot 单槽](20-用RTT替代串口并接MCUboot单槽.md)
>
> 。20 章结尾列了三条 “没做成” 的账，这一章把三条全部做掉，并且都用真板证据收尾。
> **本篇实测环境**
>
> ：Win11 + pwsh 7 + Zephyr 4.5.99 + SDK 1.0.1、
>
> `blackpill_f411ce`
>
> （512 KB / 128 KB）、DAP-Link（
>
> `COM10`
>
>  是它的 VCP）、OpenOCD。
> 一句话结论：
>
> **serial recovery 在 Zephyr 这棵树上不是 “能不能加” 的问题，是 “窗口留给你的时间比想象中短” 的问题**
>
> 。分区够、配置对，剩下全是时序。
> 另：第 8 节解释了 “烧完 v2 呼吸灯怎么没了”——
>
> **不是 bug，是&#x20;**
>
> `f411_rtt`
>
> **&#x20;本来就没带 PWM**
>
> 。顺着这件事把呼吸灯搬回 v3；搬完发现 shell 被 PWM 线程饿死，又出了一版 v4 把优先级理顺。顺带记下两个调试器采样的坑。



***

## 1. 先把 20 章那三条账对一遍



| 20 章的说法                | 当时的依据                            | 现在的事实                                                                                                |
| ---------------------- | -------------------------------- | ---------------------------------------------------------------------------------------------------- |
| serial recovery 没接：缺通路 | 本机枚举不到 COM 口，venv 里没有 mcumgr 客户端 | ✅ **接上了**：`COM10`（DAP-Link VCP）真的接在 USART1 的 PA9/PA10 上；客户端自己写，`list` / `upload` / `reset` 全跑通       |
| 双槽没评估；分区该按 48 KB 重排    | boot 已占 66%，32 KB 放不下 UART+zcbor | ✅ **重排了**：boot 48 KB（实测 75.5%）、slot0 464 KB，`chainload offset: 0xc000` 在日志里可查                        |
| boot 与 APP 共用控制块没做     | 两镜像缓冲参数未对齐                       | ✅ **对齐了**：两个 ELF 的 `_SEGGER_RTT` 都是 `0x20000500`，运行时在同一块 CB 上先看到 `Starting bootloader`、后看到 `uart:~$` |

三条里最值钱的一条是第三条：它不是 “顺手做的优化”，而是**同一根调试线在两颗镜像之间不换地址、不换布局**—— 这正是 20 章 §2 里那套手写 RTT “幂等 init” 想达到的效果，只不过在 Zephyr 里它是编译期参数对齐的结果。



***

## 2. 分区重排：32/128/128/128 → 48/464



![同一块 512 KB Flash，两套分区](assets/f411-flash-map-48k.svg)

板级 dts（`zephyr\boards\weact\blackpill_f411ce\blackpill_f411ce.dts`）自带的五段布局是给**双槽 + scratch** 准备的。单槽模式下 `slot1_partition` 和 `scratch_partition` 一次都不会被 `flash_area_open`，留着只是占地址空间；而 boot 段只有 32 KB，加上 serial recovery 后装不下。

### 2.1 为什么是 “删掉重建”，不是 “就地改 reg”

就地改 `reg` 是最省事的写法，但节点名会和新地址对不上：



```
/* 这样写，dtc 每条都报 unit_address_vs_reg 警告 */
slot0_partition: partition@20000 {
	reg = <0x0000c000 DT_SIZE_K(464)>;   /* 名字写 @20000，地址是 0xC000 */
};
```

所以整块删掉再重建，节点名和地址就一致了：



```
&flash0 {
	/delete-node/ partitions;

	partitions {
		ranges;
		#address-cells = <1>;
		#size-cells = <1>;

		boot_partition: partition@0 {
			compatible = "zephyr,mapped-partition";
			reg = <0x00000000 DT_SIZE_K(48)>;
			label = "mcuboot";
			read-only;
		};

		slot0_partition: partition@c000 {
			compatible = "zephyr,mapped-partition";
			reg = <0x0000c000 DT_SIZE_K(464)>;
			label = "image-0";
		};
	};
};
```

> **这份分区表必须写两遍**
>
> ：一遍在应用侧 
>
> `boards\blackpill_f411ce.overlay`
>
> ，一遍在 
>
> `sysbuild\mcuboot.overlay`
>
> 。两个镜像是各自编译的，各自读自己的 devicetree；只要有一处没跟着改，bootloader 认为 slot0 在 A、应用认为在 B，现象是 “校验过了、跳过去、立刻挂”。两个文件里我都加了 “改一处必须改两处” 的注释。

### 2.2 尺寸账（实测）



| 镜像                                  | text + data | 分区容量             | 占用        | 对比上一轮                 |
| ----------------------------------- | ----------- | ---------------- | --------- | --------------------- |
| MCUboot（含 serial recovery + INF 日志） | 37128 B     | 49152 B（48 KB）   | **75.5%** | 21.7 KB / 32 KB（66%）  |
| 应用 v2                               | 73924 B     | 475136 B（464 KB） | 15.6%     | 73.6 KB / 128 KB（56%） |

boot 从 21.7 KB 涨到 37.1 KB，多出来的 15.4 KB 就是 `MCUBOOT_SERIAL` 选的这一串：`SERIAL` + `UART_INTERRUPT_DRIVEN` + `ZCBOR` + `BASE64` + `CRC`。这个增量正好把 32 KB 撑爆 ——20 章那句 “分区得按 48 KB 重排”，现在有 75.5% 这个实测数支撑。



***

## 3. 两根线不能指向同一个设备

`Kconfig.serial_recovery` 里 `BOOT_SERIAL_UART` 的帮助文字写得很直白：串口设备**先看 chosen&#x20;**`zephyr,uart-mcumgr`**，没有才退回&#x20;**`zephyr,console`；而 `serial_adapter.c` 顶部有硬约束：



```
#if defined(CONFIG_BOOT_SERIAL_UART) && defined(CONFIG_UART_CONSOLE) && \
    (!DT_HAS_CHOSEN(zephyr_uart_mcumgr) ||                              \
     DT_SAME_NODE(DT_CHOSEN(zephyr_uart_mcumgr), DT_CHOSEN(zephyr_console)))
#error Zephyr UART console must be disabled if serial_adapter module is used.
#endif
```

板级 dts 默认 `console = &usart1`，而 DAP-Link 的 VCP 接的就是 USART1 —— 所以 **mcumgr 必须跑在 usart1 上，console 只能搬走**。搬到 RTT 正好一举两得：既解了冲突，又顺手把 “两镜像共用控制块” 这件事做了。



```
/* sysbuild/mcuboot.overlay */
/ {
	rtt0: rtt-uart-0 {
		compatible = "segger,rtt-uart";
		status = "okay";
	};

	chosen {
		zephyr,console = &rtt0;
		zephyr,uart-mcumgr = &usart1;
	};
};
```

编译产物里可以直接核对这两个 chosen 落到了谁头上（`build\...\mcuboot\zephyr\include\generated\zephyr\devicetree_generated.h`）：



```
#define DT_CHOSEN_zephyr_console       DT_N_S_rtt_uart_0
#define DT_CHOSEN_zephyr_uart_mcumgr   DT_N_S_soc_S_serial_40011000   /* usart1 */
```

### 3.1 bootloader 侧的完整配置



```
# ---- 与 app 逐字一致的 RTT 参数（见 §7）----
CONFIG_USE_SEGGER_RTT=y
CONFIG_SEGGER_RTT_SECTION_CUSTOM=y
CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=1024
CONFIG_SEGGER_RTT_BUFFER_SIZE_DOWN=256
CONFIG_SEGGER_RTT_MAX_NUM_UP_BUFFERS=2
CONFIG_SEGGER_RTT_MAX_NUM_DOWN_BUFFERS=1

CONFIG_SERIAL=y
CONFIG_UART_RTT=y
CONFIG_CONSOLE=y
CONFIG_UART_CONSOLE=y

# ---- serial recovery ----
CONFIG_MCUBOOT_SERIAL=y
CONFIG_BOOT_SERIAL_UART=y
CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=n        # 本板没有 mcuboot-button0 这个 DT alias
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT=6000
CONFIG_BOOT_ERASE_PROGRESSIVELY=y          # 边收边擦，避免先擦 464 KB
CONFIG_BOOT_MGMT_ECHO=y
```

`CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=n` 是必须写的：这个符号 `default y if GPIO`，而 GPIO 进入方式要 `mcuboot-button0` 这个 DT alias，本板只有 `KEY`（`gpioa 0`）没有 alias，开着会直接编不过。



***

## 4. 自己写一个 SMP-over-console 客户端

PyPI 上没有能用的 mcumgr 客户端（`mcumgr-client` 不存在，`mcumgr` 0.0.1 是占位包），但这套 “串口协议” 其实只有两层：**base64 折行外壳 + zcbor 编好的 SMP 包**，两层都写死在 `boot_serial.c` 里。

### 4.1 帧格式（从源码抄的，不是猜的）



| 段          | 长度       | 说明                                                      |
| ---------- | -------- | ------------------------------------------------------- |
| `totlen`   | 2 B，大端   | = 8 (SMP 头) + payload + 2 (CRC)，**不含自己这 2 字节**          |
| `nmgr_hdr` | 8 B      | `op(1) flags(1) len(2,BE) group(2,BE) seq(1) id(1)`     |
| payload    | `len` 字节 | CBOR，例如 `{"image":0,"data":<bstr>,"len":74000,"off":0}` |
| `crc16`    | 2 B，大端   | CRC-16/ITU-T（poly 0x1021、init 0）算在 `hdr+payload` 上      |

外层：整帧 base64，按 **124 字符**折行（`BOOT_SERIAL_FRAME_MTU`），首行前缀 `06 09`、续行前缀 `04 14`，每行以 `\n` 结尾。

**CRC 的校验方式容易看漏**：`boot_serial_in_dec()` 不是 “比对我算出的值”，而是把 CRC 附在包尾再整体算一遍，**要求结果为 0**：



```
crc = crc16_itu_t(CRC16_INITIAL_CRC, out, len);   /* len 含尾部 crc 两字节 */
if (crc || len <= sizeof(crc)) { return 0; }      /* 0 才算对 */
```

命令号也照抄：`img_mgmt` 组 = 1，`state` = 0（READ），`upload` = 1（WRITE）；应答的 `nh_op` 是请求的 `nh_op + 1`。

### 4.2 客户端 `tools\ota\smp_serial.py`

只用 pyserial + cbor2，三个子命令：



```
$py = "C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\python.exe"
$t  = ".\tools\ota\smp_serial.py"

& $py $t --port COM10 --timeout 3 --retry 6 list --reset    # 复位并读镜像状态
& $py $t --port COM10 --timeout 3 --retry 6 upload --bin <zephyr.signed.bin>
& $py $t --port COM10 reset                                  # 让 bootloader 跳进新镜像
```

`--reset` 用 pyocd 发 `SYSRESETREQ`（pyocd 内置 targets 没有 F411，走通用 `cortex_m`，复位不需要 flash 算法）。

### 4.3 写这个客户端踩的八个坑



| # | 现象                                                           | 原因                                                     | 改法                                                  |
| - | ------------------------------------------------------------ | ------------------------------------------------------ | --------------------------------------------------- |
| 1 | 每片都比对的 1 s 超时，74 KB 传了 559 s                                 | 读循环 “等满超时才返回”，收到也不走                                    | 边收边试解，`totlen` + CRC 一对就立刻返回                        |
| 2 | 传到 47 KB 直接放弃                                                | 某片跨 16 KB 扇区边界，边收边擦要 1\~2 s，超时被判失败                     | 分片超时给 6 s，失败**用同一个 off 重发**（跳过去会和 `curr_off` 对不上）   |
| 3 | 换进程重新跑，pre-check 就收不到应答                                      | `timeout -= (uptime - start)` 把校验耗时算进窗口，3 s 窗口只剩 0.5 s | 窗口给 6 s（§5）                                         |
| 4 | DBG 级别日志时，窗口一次都没通                                            | 每 256 B 一条 `flash_stm32_read` 日志，把校验拖过 3 s             | 日志降到 INF（`CONFIG_LOG_DEFAULT_LEVEL=3`）              |
| 5 | `--reset` 之后一次也收不到                                           | pyocd 会话关闭到串口打开之间错过了整个窗口                               | **先开串口，再复位**（顺序写死在客户端里）                             |
| 6 | 打开串口后板子莫名复位                                                  | DAP-Link 的 VCP 把 DTR 映射到目标复位                           | 开完串口立刻 `dtr=False` / `rts=False`                    |
| 7 | `west build ... -j 3` 报 `source directory -j does not exist` | west build 没有 `-j`，它把参数当成源码目录                          | 用 `CMAKE_BUILD_PARALLEL_LEVEL`，它会连 sysbuild 的子构建一起限 |
| 8 | `cc1.exe: out of memory allocating 1411153 bytes`            | 16 GB 机器剩 2.4 GB 空闲，默认并发把编译器打爆                         | 同上，并发压到 2                                           |

另外两个和 “Zephyr 约定” 有关的坑，单独记一笔：



* `CONFIG_MCUBOOT_LOG_LEVEL=4` **不能**直接写在 `.conf` 里 —— 它是 `Kconfig.template.log_config` 生成的 int，会报 “assigned in a …”。要改级别就改 `CONFIG_LOG_DEFAULT_LEVEL`。

* 独立 app（不是 Zephyr 树内 module）不会生成 `app_version.h`，`#include <app_version.h>` 直接编译失败。镜像版本号得在 `CMakeLists.txt` 的 `project(... VERSION ...)` 里显式给；本章为了少改一处，横幅直接用字面量 `FW_TAG`。



***

## 5. 那 6 秒窗口：为什么 3 秒一次都没成



![复位后这 6 秒里到底发生了什么](assets/serial-recovery-window.svg)

`boot\zephyr\main.c` 里这段是全部原因：



```
#ifdef CONFIG_BOOT_SERIAL_WAIT_FOR_DFU
	rc = boot_console_init();                       /* ← RX 中断在这里就开了 */
	int timeout_in_ms = CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT;
	uint32_t start = k_uptime_get_32();
#endif
	/* …… boot_go() 在这里跑，要校验 74 KB …… */
#ifdef CONFIG_BOOT_SERIAL_WAIT_FOR_DFU
	timeout_in_ms -= (k_uptime_get_32() - start);    /* ← 校验耗时从窗口里扣 */
	if (timeout_in_ms <= 0) { timeout_in_ms = 1; }   /* ← 扣光了只剩 1 ms */
	boot_serial_check_start(&boot_funcs, timeout_in_ms);
#endif
```

好消息是：`boot_console_init()` 在 `boot_go()` **之前**，RX 中断和 8 个 128 B 行缓冲已经就绪，早到的帧不会丢，会排队等 `boot_serial_check_start()` 来取。

坏消息是：窗口总时长被校验吃掉。镜像 74 KB、校验 ≈ 2.5 s，于是



| 配置                          | 名义窗口 | 实际监听时间  | 结果                                             |
| --------------------------- | ---- | ------- | ---------------------------------------------- |
| `WAIT_FOR_DFU_TIMEOUT=3000` | 3 s  | ≈ 0.5 s | 主机几乎必然错过；`try_multi` 只有第 6\~8 轮（+2.6\~3.0 s）撞上 |
| `WAIT_FOR_DFU_TIMEOUT=6000` | 6 s  | ≈ 3.5 s | 第 1 轮（+0.38 s）就收到应答，upload 全程 27 s             |

一旦**收到第一条合法命令**，`boot_serial_input()` 末尾就置 `bs_entry = true`（没开 `INACTIVITY_TIMEOUT` 时），`boot_serial_read_console()` 的循环条件 `while (timeout_in_ms > 0 || bs_entry)` 从此恒真 ——**板子会一直留在 recovery**，直到你发 `reset`。这就是为什么 upload 可以慢慢传 27 秒。



***

## 6. 实跑证据

### 6.1 空槽时的 `state`



```
$ python smp_serial.py --port COM10 list --reset
reset via pyocd ...
list -> {'images': []}
```

（重排分区、只烧了 bootloader 之后，slot0 是空的。）

### 6.2 upload：74,000 B / 27.0 s / 全片 rc=0



```
image ...\zephyr.signed.bin: 74000 bytes
pre-check list -> {'images': [{'slot': 0, 'hash': b'qf\xc0\xdb...', 'version': '0.0.0'}]}
  upload 74000/74000 (100%)
uploaded 74000/74000, last rsp={'rc': 0, 'off': 74000}
耗时 27.0 s
```

分片 512 B，共 145 片；超过 `CONFIG_BOOT_SERIAL_MAX_RECEIVE_SIZE=1024` 就会拒收，所以 512 是安全值。

### 6.3 升完的 `state`：hash 变了



| 时机         | slot0 的 hash（前 8 字节）        |
| ---------- | --------------------------- |
| 升级前（v1 镜像） | `71 66 c0 db 07 3f 3c d2 …` |
| 升级后（v2 镜像） | `b2 d3 8b 09 2d 49 66 7a …` |

### 6.4 跳转与启动横幅

复位后 RTT 的 `up[0]`（bootloader 的 console）：



```
*** Booting MCUboot v2.5.0 ***
[0:0:0.0,0] <inf> mcuboot: Starting bootloader
[0:0:6.0,0] <inf> mcuboot: Bootloader chainload address offset: 0xc000
[0:0:6.0,0] <inf> mcuboot: Image version: v0.0.0
[0:0:6.0,0] <inf> mcuboot: Jumping to the first image slot
```

同一块控制块上，紧接着就是应用（`up[1]`）：



```
*** Booting Zephyr OS build 25851fa15cdc ***
=== f411_rtt ready: v2 (1.0.0) ===
[00:00:01.000,000] <inf> f411_rtt: [hb] tick=1 up0_free=0 up1_free=826
```

`chainload address offset: 0xc000` 是新分区表的直接证据；`v2 (1.0.0)` 是 “串口灌进去的镜像真的跑起来了” 的直接证据。（第 8 节会把同一颗镜像再升到 v3：横幅变成 `v3 (1.1.0, 呼吸灯回来了)`，通路一个字节都没改。）



***

## 7. boot 与 APP 共用同一块 RTT 控制块

这件事在 Zephyr 里**不是写代码，是把六个参数对齐**。

### 7.1 静态证据：两个 ELF 同址



```
& $nm "$bd\mcuboot\zephyr\zephyr.elf" | Select-String "_SEGGER_RTT$"
& $nm "$bd\f411_rtt\zephyr\zephyr.elf" | Select-String "_SEGGER_RTT$"
```



```
mcuboot: 20000500 B _SEGGER_RTT
app    : 20000500 B _SEGGER_RTT
```

偏移怎么来的：`.rtt_buff_data` 从 RAM 起始（`0x20000000`）开始排，先 down (256 B)、再 up (1024 B)，控制块按 `SEGGER_RTT_CB_ALIGNMENT`（默认 16）对齐 → `0x20000500`。**只要两镜像的 down/up 容量一样，这个偏移就一样**；差一个数，主机按同一地址读到的就是两块布局不同的 “假” 控制块。

### 7.2 运行时证据：同一块 CB，先 boot 后 app

复位后按时间采样 `0x20000500`，`up[0]` 里先后出现：



```
*** Booting MCUboot v2.5.0 *** / Starting bootloader / chainload offset: 0xc000
→ 然后（还是同一块 CB）→ uart:~$      ← 应用 shell 的提示符
```

关键点：主机**不需要重新扫内存**。`SEGGER_RTT_INIT_MODE_STRONG_CHECK` 会在应用初始化时校验魔数，发现 bootloader 已经建好了 CB，就复用而不是重建。

### 7.3 必须逐字一致的六个参数



| 参数                                       | 两镜像取值                                                   |
| ---------------------------------------- | ------------------------------------------------------- |
| `CONFIG_SEGGER_RTT_BUFFER_SIZE_UP`       | 1024                                                    |
| `CONFIG_SEGGER_RTT_BUFFER_SIZE_DOWN`     | 256                                                     |
| `CONFIG_SEGGER_RTT_MAX_NUM_UP_BUFFERS`   | 2                                                       |
| `CONFIG_SEGGER_RTT_MAX_NUM_DOWN_BUFFERS` | 1                                                       |
| `CONFIG_SEGGER_RTT_SECTION_CUSTOM`       | y（`.rtt_buff_data`，`CONFIG_SEGGER_RTT_CB_ALIGNMENT=16`） |
| `CONFIG_USE_SEGGER_RTT`                  | y                                                       |

### 7.4 一个诚实的边界：控制块共用，缓冲区不一定

控制块（描述符表）共用，但**通道 1 的数据缓冲区不会**。`LOG_BACKEND_RTT` 是各镜像自己 `SEGGER_RTT_ConfigUpBuffer(1, "Logger", buf, …)` 注册的，`up[1]` 的 `pBuffer` 在 bootloader 里是它的 `.bss`（比如 `0x2000168E`）、在应用里是应用的 `.bss`（比如 `0x20000C44`）。

所以准确的表述是：**控制块同址、布局同构；通道缓冲随镜像搬家，读的一方要按描述符走，不能把地址写死**。`tools\rtt\rtt_probe.py` 就是这么做的 —— 每次读都重读 `WrOff/RdOff` 和 `pBuffer`，不缓存。



***

## 8. 呼吸灯去哪了：它本来就不在 `f411_rtt` 里

> 一句话：
>
> **不是灯坏了，是跑错了 app**
>
> 。

v2 烧上去之后，板子上的灯不呼吸了。查一遍就明白：呼吸灯的代码从头到尾只存在于 `applications\stm32f4\f411_breath`，而板子上跑的是 `f411_rtt`。后者是 20 章为了验证 “RTT 能当串口用” 新建的最小 app—— 只有一个心跳线程和四条 shell 命令，从来没有 PWM。

### 8.1 两个 app 的分工



| 能力                           | `f411_breath`                | `f411_rtt`（v2）                    | `f411_rtt`（v3）                |
| ---------------------------- | ---------------------------- | --------------------------------- | ----------------------------- |
| PC13 呼吸灯                     | 1 kHz 软件 PWM + sin² 曲线       | 无，只有静态 GPIO                       | **搬回来了**，独立线程                 |
| 按键 PA0                       | 20 帧去抖，切呼吸开 / 关              | 无                                 | 无（沿用 v2）                      |
| 日志                           | 每 2 s `printk` 一帧统计          | 每 1 s `LOG_INF` 心跳                | 两者都有，都走 `up[1]`               |
| shell                        | 无                            | `info` / `stat` / `led` / `reset` | 同上，`led` 扩成 `breath\|on\|off` |
| RTT console                  | 靠 `rtt_console_only.conf` 选配 | 默认就是                              | 默认就是                          |
| MCUboot 单槽 + serial recovery | 无                            | 有                                 | 有                             |

这张表也把 20 章那套流程的代价说清楚了：**RTT/OTA 这条线是拿 “app 更小、功能更少” 换来的**。想要呼吸灯，就得把它搬进新 app，而不是指望 “烧了个 bootloader，灯应该继续闪”。

### 8.2 那个看起来像凶手的东西：`&timers4 { status = "disabled"; }`

`f411_rtt\boards\blackpill_f411ce.overlay` 里把 `i2c1 / spi1 / rtc / usbotg_fs / adc1 / timers4` 全部 `disabled` 掉了，粗看像是 “把 PWM 关了”。

不是。这颗灯在 **PC13** 上，而 F411 的 PC13 只复用给 RTC/TAMP，**没有任何 TIMx\_CHy 通道能连到它**—— 所以 `f411_breath` 从一开始用的就是软件 PWM，跟 `timers4` 一点关系都没有。`timers4` 的 PWM 通道在 PB6/PB7 上，那是 `f411_hwpwm` 那个 app 用的。

关掉 `timers4` 只省几 KB flash/RAM。**“看到 disabled 就以为是自己关的” 是这类排查里最常见的误判**；判据永远应该是 “这颗引脚到底有没有定时器通道”，不是配置文件里写了什么。

### 8.3 搬回来的做法：多开一个线程，别占住 shell

从 `f411_breath` 只搬三样东西：LUT、1 kHz 帧、`k_busy_wait` 切占空比。真正要重新想的是**放在哪儿跑**：



| 做法                                            | 结果                                           |
| --------------------------------------------- | -------------------------------------------- |
| 塞进 `main()` 的 `while (1)`（`f411_breath` 就是这样） | shell 线程几乎拿不到 CPU，`led` / `stat` 命令等于摆设      |
| 独立线程、优先级 6（低于 shell/hb 的 5）                   | 忙等的帧能被 shell 和日志抢占；代价是偶尔一帧被拉长，用 `late` 计数记下来 |

线程本体（节选，完整见 `applications\stm32f4\f411_rtt\src\main.c`）：



```
static void breath_thread(void *p1, void *p2, void *p3)
{
	while (1) {
		if (!atomic_get(&breath_on)) {          /* led off 之后交还 CPU */
			gpio_pin_set_dt(&led, 0);
			k_msleep(20);
			continue;
		}

		uint32_t t0 = k_cycle_get_32();
		uint16_t on_us = duty_lut[step];        /* 65 档 sin²，0…1000 µs */

		if (on_us > 0) {
			gpio_pin_set_dt(&led, 1);       /* ACTIVE_LOW → 引脚低 = 亮 */
			k_busy_wait(on_us);
		}
		gpio_pin_set_dt(&led, 0);
		k_busy_wait(PWM_PERIOD_US - on_us);

		/* 帧长统计 → 每 2 s 一条 [breath] 日志（和 [hb] 同走 up[1]） */
	}
}

K_THREAD_DEFINE(breath_tid, 1024, breath_thread, NULL, NULL, NULL, BREATH_PRIORITY, 0, 0);
```

`led` 命令必须跟着改：原来的 `led on|off` 直接写电平，和 PWM 抢同一根引脚。现在 `led breath` 把引脚交回 PWM；`led on|off` 先 `atomic_set(&breath_on, 0)` 停掉呼吸，再手动接管。PC13 是 ACTIVE\_LOW，所以 “逻辑 1 = 引脚低 = 亮” 这条老规矩不变。

### 8.4 实测：v2 → v3 → v4，全程走 serial recovery



| 项目                       | v2             | v3（呼吸灯回来）                 | v4（shell 也回来了）                                |
| ------------------------ | -------------- | ------------------------- | --------------------------------------------- |
| payload（`zephyr.bin`）    | 74,000 B       | 75,036 B                  | 75,032 B                                      |
| 签名包（`zephyr.signed.bin`） | 74,000 B       | 75,076 B                  | 75,072 B                                      |
| 上板                       | 27.0 s / 145 片 | `75,076/75,076 全 rc=0`    | `75,072/75,072 全 rc=0`                        |
| 多出来的东西                   | —              | 1 KB 线程栈 + 130 B LUT + 计数 | 两行 Kconfig（shell 优先级）                         |
| shell 回包                 | 没测过            | **没有**（被 PWM 饿死，见 8.5）    | `info` / `stat` / `led off` / `led breath` 全有 |

升完 8 s 后读 RTT，`up[1]` 里同时有横幅、心跳和呼吸统计：



```
=== f411_rtt ready: v4 (1.2.0, 呼吸灯+shell) ===
... led0=gpio@40020800 pin 13, soft PWM 1000 us frame（PC13 没有 TIMx 通道）
[hb] tick=1 up0_free=662 up1_free=686
[breath] duty= 778 us frame avg=1005 min=1002 max=1185 late=1
```

`frame avg ≈ 1005 µs` 和 15 章在 `f411_breath` 上测到的一致 ——**多了一个 shell 线程、一块 bootloader 和两块 RTT 缓冲之后，1 kHz 帧没被撑歪**；`late=1` 就是那一帧被日志抢占的代价，下一次统计又回到 0。

### 8.5 撞出来的副作用：PWM 线程把 shell 饿死了

v3 烧上去，灯是呼吸了，但 `uart:~$` 之后敲什么都不回。查下来不是 RTT 链路的问题，是**线程优先级**：



| 线程       | 优先级                                                                        | 说明                        |
| -------- | -------------------------------------------------------------------------- | ------------------------- |
| `main`   | 0                                                                          | 初始化完就退出                   |
| shell    | **14**（`K_LOWEST_APPLICATION_THREAD_PRIO`，本工程 `NUM_PREEMPT_PRIORITIES=15`） | 默认值，很多人以为 shell 是 “高优先级”  |
| `hb`     | 5                                                                          | 每秒一条日志                    |
| `breath` | 6                                                                          | 1 kHz 忙等，**整帧都不主动让出 CPU** |

`k_busy_wait` 是死等，不会触发调度；优先级 6 的线程一旦进入循环，优先级 14 的 shell 线程就永远排不上。现象很误导：**日志照常刷、灯照常呼吸、只有命令没反应**—— 因为日志和呼吸都跑在优先级 5/6 上。

修法不是 “降 PWM 优先级”（那 1 kHz 帧就保不住了），而是把 shell 提到 PWM 之上：



```
CONFIG_SHELL_THREAD_PRIORITY_OVERRIDE=y
CONFIG_SHELL_THREAD_PRIORITY=4
```

v4 上重新用 RTT 注入命令，`down[0]` 的 `RdOff` 开始跟着 `WrOff` 走，回包也回来了：



```
uart:~$ info
board  : blackpill_f411ce/stm32f411xe
kernel : 4.5.99
rtt cb : 0x20000500  2 up / 1 down

uart:~$ led off
led off（呼吸已停）          <- 随后 20 次快照全是“灭”，占到 20/20

uart:~$ led breath
led breath: ON               <- 20 次快照 3 灭 17 亮，回到呼吸
```

这条坑的通用形态是：**加一个 “实时性优先” 的任务，把原来那个 “平时很闲、但必须在场” 的任务挤成了僵尸**。判据不是 “有没有报错”，而是 “那个任务该做的事还做不做”。

### 8.6 两个假象：我第一次读出来的是 “灯根本不亮”

想用 DAP-Link 直接读 `GPIOC->ODR` 证明 PWM 在跑，结果连读 20 次全是同一个值：第一次全 `0x00000000`（亮），换一次连接又全是 `0x00002000`（灭）。看着像 PWM 停了，其实是两个坑叠在一起：



| 坑             | 现象                                     | 原因                                                                      |
| ------------- | -------------------------------------- | ----------------------------------------------------------------------- |
| 运行中读外设寄存器     | 连续读到完全相同的值                             | 目标在跑时 `read_memory_block8` 一次一个字节，中间被抢占 / 总线忙就返回陈旧值。**停核再读才准**          |
| 采样和 1 kHz 帧锁相 | 20 ms 间隔采样，20 ms 正好是 20 个整帧 → 永远落在同一相位 | 固定间隔采样周期信号，看到的是 “某个相位”，不是平均值；用 `time.sleep` 做抖动也不行（Windows 粒度 1\~15 ms） |

正确做法（`.work\led_halt_probe.py`）：随机延时 0.5\~8 ms → `halt` → 读 `ODR` 的 `bit13` → `resume`。核心停住时引脚电平冻结，每个快照就是波形上一个随机相位点：



![halt 快照取相位：7 亮 / 13 灭 ≈ 35% 平均占空比](assets/breath-halt-sampling.svg)



```
snapshot  0  ODR=0x00002000  bit13=1 灭
snapshot  1  ODR=0x00000000  bit13=0 亮
...
bit13=1(灭) 占 13/20 = 65%，即平均占空比约 35%
```

20 个快照 7 亮 13 灭 ≈ 35% 平均占空比，说明**引脚真的在 1 kHz 上翻转**，而且那一刻曲线正处在 LUT 上 35% 的那一档。这条经验比这次任务本身更值钱：**凡是要用调试器 “看” 波形，先算清楚你的采样周期和被测频率是什么关系。**



***

## 9. 还没做的，说清楚



* **双槽没做**：重排后 slot0 464 KB，但 slot1 已经被删掉。要 A/B 就得重新规划（464/2 ≈ 232 KB 也够，但 boot 得再挤），而且 `MCUBOOT_MODE_SINGLE_APP` 的语义就是 “应用不能自己写 secondary slot”，换双槽等于换一套升级策略。

* **签名仍是 NONE**：只做 hash 校验，`SB_CONFIG_BOOT_SIGNATURE_TYPE_NONE=y`。上生产要换 RSA/ECDSA 并在 `mcuboot.conf` 里给 key，同时决定公钥怎么落到板上。

* **raw 协议没试**：`CONFIG_BOOT_SERIAL_RAW_PROTOCOL` 省掉 base64（约快 25%），但失去换行重同步能力，输入超时逻辑是另一套（`BOOT_SERIAL_RAW_PROTOCOL_INPUT_TIMEOUT`），本章没动。

* **官方 mcumgr 客户端没接**：客户端是自己写的，只覆盖了 `state` / `upload` / `reset` / `echo`。要做镜像确认、镜像列表、OS 组，得继续补 CBOR 结构。

* `upload`**&#x20;慢**：27 s / 74 KB ≈ 2.7 KB/s。瓶颈不在 115200（理论 11.5 KB/s），在每片一次往返 + 边收边擦（16 KB 扇区约 1\~2 s）。要提速就加大分片（上限受 `BOOT_SERIAL_MAX_RECEIVE_SIZE=1024` 约束）或关掉 `BOOT_ERASE_PROGRESSIVELY` 换成 “先整段擦”。

* `WAIT_FOR_DFU`**&#x20;让每次正常启动都多等 6 s**：这是台架配置。真要出货应改成 GPIO / 按键进入（本板得先给 `KEY` 加 `mcuboot-button0` alias），或把窗口缩到 1\~2 s 并接受 “只有上电瞬间能进”。

* **shell 的 “输入方向” 是本轮才真正验通的**：`.work\rtt_roundtrip.py` 一边排空 `up[0]` 一边往 `down[0]` 写命令，靠 `RdOff` 是否前进判断 shell 吃没吃。它第一次踩的坑是**写&#x20;**`WrOff`**&#x20;漏了控制块基址**（写到了绝对地址 `0x54`），于是 “命令没反应” 被误判成链路坏了 —— 排查这类问题，先确认自己写的是描述符里的那个字段，再怀疑固件。



***

## 10. 自己核对的四条命令



```
# ① 分区与镜像版本（看 chainload 偏移是不是 0xc000）
Select-String -Path ".\build\stm32f4\f411_rtt\sysbuild2\mcuboot\zephyr\.config" -Pattern "SINGLE_APPLICATION_SLOT|BOOT_VALIDATE_SLOT0"

# ② 两镜像的 RTT 控制块是不是同址
& "C:\Users\xiao1\zephyr-sdk-1.0.1\gnu\arm-zephyr-eabi\bin\arm-zephyr-eabi-nm.exe" `
    ".\build\stm32f4\f411_rtt\sysbuild2\f411_rtt\zephyr\zephyr.elf" | Select-String "_SEGGER_RTT$"

# ③ 链路是否真的通（不需要装 mcumgr）
& "C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\python.exe" `
    ".\tools\ota\smp_serial.py" --port COM10 --timeout 3 --retry 6 list --reset

# ④ 灯到底在不在呼吸（别用运行中读寄存器，用 halt 快照）
& "C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\python.exe" `
    ".\.work\led_halt_probe.py"
```

判据：② 必须是 `20000500`；③ 必须打出 `{'images': [{'slot': 0, ...}]}` 而不是 `None`；④ 的 20 个快照里必须**亮灭都有**（全亮或全灭都说明采样锁相了，重跑）。
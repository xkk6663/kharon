# 19 F411 的 OTA 主线一次讲完：RTT → serial recovery → 签名 → 0 秒启动 → 双槽的边界

> **这是一篇合并稿**：原来的 `19-验收记录`、`20-用RTT替代串口`、`21-serial-recovery`、`23-bootloader收尾三步`、`24-今天这轮` 五篇合成这一篇，原文件已挪到 `archive/2026-11-26/`（确认无用可整包删除）。
> 那一篇 `22-公网OTA全量验收` 讲的是 ESP32-S3 那条线（配套 17.12），不属于这里，留在原处。
>
> **实测环境**：Win11 + pwsh 7 + Zephyr 4.5.99 + SDK 1.0.1、`blackpill_f411ce`（512 KB / 128 KB 扇区）、DAP-Link（VCP=`COM10`）、OpenOCD、`imgtool.py`。
>
> 一句话：**这条线从"日志搬个家"一路做到"只按按键才进 recovery、启动 0.256 s"，中间每个结论都有板子上的证据；唯一没做成的是双槽——它不是配置写错，是 512 KB / 128 KB 扇区的几何算不出来。**

![512 KB 的扇区几何决定了双槽能不能落](assets/why-no-dual-slot-f411.svg)

---

## 1. 主线全景：六步、六个判据

| 步 | 做成什么 | 判据（板子上能看到的） |
|---|---|---|
| 1 | RTT 接管 printk（零代码） | `_SEGGER_RTT` 出现在 `.rtt_buff_data`，心跳日志 2 s 一条 |
| 2 | RTT 当串口用，挂 shell | `uart:~$` 回包，`info` 打出 `0x20000500 2 up / 1 down` |
| 3 | sysbuild + MCUboot **单槽** | `chainload address offset` 出现，坏镜像被拒 |
| 4 | **serial recovery** + 分区重排 48 K/464 K | `upload` 74 KB 全片 `rc=0`，重启后横幅换版本 |
| 5 | 收口三步：按键入口、raw 帧、ECDSA | 启动 6.0 s→1.0 s；上传 27.0 s→15.0 s；旧镜像 `No signature found` |
| 6 | 出货档 0 秒启动 / 双槽评估 | `[0:0:0.256]`；双槽：写完 64 B 被收尾擦除抹回 `FF` |

---

## 2. RTT 替代串口：要写的不是驱动，是配置

![两条通路：串口走引脚，RTT 走内存](assets/rtt-vs-serial.svg)

### 2.1 为什么非搬不可

1. **引脚会打架**：日志和协议外设共用一个 USART，就只能在"能调试"和"能通信"里二选一。
2. **日志和命令抢同一行**：回包被日志切成半行，脚本没法解析。
3. **串口解析要自己扛状态机**：行缓冲、超时、读指针回写，出事最难查。

### 2.2 换到 Zephyr，省掉的是这些活

| 自己写要做的 | Zephyr 里的对应物 |
|---|---|
| 改 3 份 `.ld` 把控制块切到 RAM 尾部 | `CONFIG_SEGGER_RTT_SECTION_CUSTOM`（一行配置） |
| `main()` 第一句 `xxxRtt_Init()` | `SYS_INIT(rtt_init, PRE_KERNEL_1, …)` |
| 自己写幂等 init（boot 与 APP 共用控制块） | `CONFIG_SEGGER_RTT_INIT_MODE_STRONG_CHECK` |
| 手写行缓冲 + 轮询 + 读指针回写 | `uart_rtt` 驱动 + shell 线程 |
| 手写命令参数解析 | `SHELL_CMD_REGISTER` |

### 2.3 第一步：只开 `rtt-console`（零代码）

前提：`SEGGER_RTT.c` 得先在树里（`west update segger`），否则链接期报找不到源文件。

```powershell
west build -p always -b blackpill_f411ce -d $ws\build\stm32f4\f411_breath\rtt . `
  --snippet rtt-console -- "-DEXTRA_CONF_FILE=rtt_console_only.conf"
west flash -d $ws\build\...\rtt -r openocd --config $ws\tools\openocd\stm32f4-dap.cfg
```

`--snippet rtt-console` 就三行配置（`USE_SEGGER_RTT` + `CONSOLE` + `RTT_CONSOLE`）。但必须再加一个 `rtt_console_only.conf`：

```conf
CONFIG_UART_CONSOLE=n      # 两个 console 驱动同优先级 60，谁最后 init 谁赢
```

实测：`_SEGGER_RTT` = `0x20000410`，3 up / 3 down，`up[0]=1024 B`、`down[0]=16 B`；1 kHz 软 PWM 帧 `avg=1005 µs` 与加 RTT 之前一致。

![四级台阶](assets/rtt-config-ladder.svg)

![RTT 在 RAM 里长什么样](assets/rtt-ram-map.svg)

三个不看代码会猜错的点：
- 通道容量是**编译期常量**，`down[0]` 默认 16 B，装不下一条命令。
- 控制块被 `.rtt_buff_data` 钉在 RAM 起址，所以"改 .ld"在 Zephyr 里不存在。
- `up[1]` 的缓冲不与控制块相邻，主机只能从描述符的 `pBuffer` 取，别假设连续。

这一步的边界很明确：**能打印，收不到**——`RTT_CONSOLE` 只接管输出钩子。

### 2.4 第二步：把 shell 挂到 RTT

```dts
/* boards/blackpill_f411ce.overlay */
/ {
    rtt0: rtt-uart-0 {
        compatible = "segger,rtt-uart";
        status = "okay";
    };
    chosen {
        zephyr,console    = &rtt0;
        zephyr,shell-uart = &rtt0;
    };
};
```

`rtt0` 这个 **label 是硬要求**：`Kconfig.rtt` 用 `dt_nodelabel_enabled_with_compat(rtt0, …)` 决定要不要编驱动，少一个字驱动就不进构建，而且不报错。

```conf
CONFIG_USE_SEGGER_RTT=y
CONFIG_UART_RTT=y
CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=1024     # down 默认 16 B，装不下命令
CONFIG_SEGGER_RTT_BUFFER_SIZE_DOWN=256
CONFIG_SHELL=y
CONFIG_SHELL_BACKEND_SERIAL=y
CONFIG_SHELL_BACKEND_SERIAL_INTERRUPT_DRIVEN=n   # uart_rtt 没有 irq 实现
CONFIG_SHELL_ASYNC_API=n
CONFIG_UART_ASYNC_API=n
CONFIG_SHELL_LOG_BACKEND=n                        # 否则日志在 up[0]/up[1] 各抄一份
```

实测：FLASH 73,908 B（14.10%）、RAM 15,104 B；`.rtt_buff_data` = `0x20000000..0x20000560`；控制块 `0x20000500`，2 up / 1 down；`info` / `stat` 回环通。

### 2.5 主机侧：为什么不用 `pyocd rtt`

两个原因：交互式 stdio 不适合脚本验收；pyocd 没有 F411 内置 target（用通用 `cortex_m` 绕开）。于是有了 `tools/rtt/rtt_probe.py`，三个设计点必须照做：

| 点 | 为什么 |
|---|---|
| 每次读写前**重读** `RdOff`/`WrOff` | 描述符是固件与主机共用的可变状态，缓存 = "旧 RdOff 配新 WrOff"（第一版因此把同一段日志读了 31 KB） |
| 剩余空间按 `used=(wr-rd)%size` 反推 | `rd==wr` 既空又满，`(rd-wr)%size` 会把空算成 0 |
| 先写数据、再提交 `WrOff` | 与固件"先提交读指针再执行回调"同一条原则 |

---

## 3. 单槽 MCUboot：sysbuild 三层配置 + 四组校验

### 3.1 三个文件各管什么

| 文件 | 管什么 | 单槽阶段取值 |
|---|---|---|
| `sysbuild.conf` | 选 bootloader / 模式 / 签名 | `BOOTLOADER_MCUBOOT=y`、`MCUBOOT_MODE_SINGLE_APP=y`、`BOOT_SIGNATURE_TYPE_NONE=y` |
| `sysbuild/mcuboot.conf` | **只作用于 bootloader 镜像** | `SIZE_OPTIMIZATIONS=y`、`LOG=n`、`ASSERT=n` |
| `boards/blackpill_f411ce.overlay` | 应用自己的 DT | 必须补 `chosen zephyr,code-partition = &slot0_partition` |

第三条最容易漏：少了 `code-partition`，应用按 `zephyr,flash` 链到 `0x08000000`，与 boot 约定的偏移不一致，现象是"校验过了、跳过去、立刻挂"。

### 3.2 为什么先选 `NONE`（只有 hash）

`SINGLE_APPLICATION_SLOT` 的官方语义是"应用不能自己写 secondary slot，升级必须走 serial recovery"——正是原来"YMODEM 直写、不回滚"那套的等价物。判据上它比"回读 CRC32 + Reset 向量范围"更强一档：

| 判据 | 证明了什么 | 漏掉什么 |
|---|---|---|
| 回读 CRC32 | 字节传对了 | 证明不了"这是合法镜像" |
| Reset 向量范围 | 入口看着像代码 | 证明不了正文没被截断 |
| **MCUboot TLV + SHA256** | 头在、散列对、长度自洽 | 不防"有人故意做了个合法镜像"（那才要签名） |

### 3.3 四组校验：把"上传成功 ≠ 升级成功"变成判据

![跳不跳，由 bootloader 决定](assets/boot-verify-gate.svg)

| 用例 | 手段 | 结果 |
|---|---|---|
| 正常启动 | 烧 `zephyr.signed.hex` | 应用跑到，`info`/`stat` 正常 |
| 无 TLV 的镜像 | 灌未签名 `zephyr.hex` | 控制块全 `0x00` → 应用没起 |
| 结构合法、正文翻 1 bit | `signed.hex` 改一位后灌入 | 控制块仍是垃圾 → 应用没起 |
| 恢复 | 重烧合法镜像 | `uptime 4540 ms / hb 4` |

第三行是关键：向量表和 TLV 头都没动，若被跳过去最可能是野向量硬 fault；它没被跳，说明拦在跳转之前，只可能由 hash 造成。

**判据："应用起没起来"只看 RTT 控制块里有没有 `SEGGER RTT` 魔数**——不看烧录返回码，也不看日志里的 "complete"。

---

## 4. serial recovery：分区、两根线、自写客户端、6 秒窗口的真相

### 4.1 分区重排：48 K / 464 K

![同一块 512 KB Flash，两套分区](assets/f411-flash-map-48k.svg)

板级 dts 自带的五段布局是给双槽 + scratch 用的；单槽模式下 `slot1_partition` / `scratch_partition` 一次都不会被打开，白占地址。而 boot 段 32 KB 加上 serial recovery 装不下。所以**整块删掉重建**（就地改 `reg` 会让节点名与地址不一致，dtc 每条都警告）：

```dts
&flash0 {
    /delete-node/ partitions;
    partitions {
        ranges; #address-cells = <1>; #size-cells = <1>;
        boot_partition: partition@0 {
            compatible = "zephyr,mapped-partition";
            reg = <0x00000000 DT_SIZE_K(48)>;
            label = "mcuboot"; read-only;
        };
        slot0_partition: partition@c000 {
            compatible = "zephyr,mapped-partition";
            reg = <0x0000c000 DT_SIZE_K(464)>;
            label = "image-0";
        };
    };
};
```

**这份表要写两遍**：应用侧一份、`sysbuild/mcuboot.overlay` 一份。哪个镜像读不到自己的 devicetree，就表现为"校验过、跳过去、立刻挂"。

尺寸账：MCUboot 37,128 B / 49,152 = **75.5%**（多出的 15.4 KB 就是 `SERIAL+UART_INTERRUPT_DRIVEN+ZCBOR+BASE64+CRC`）；应用 v2 73,924 B / 475,136 = 15.6%。

### 4.2 两根线不能指向同一个设备

`Kconfig.serial_recovery` 的帮助文字与 `serial_adapter.c` 顶部的 `#error` 一起说明：`BOOT_SERIAL_UART` 不能和 `UART_CONSOLE` 共用同一个节点。板级 dts 默认 `console = &usart1`，而 DAP-Link 的 VCP 就在 USART1 上——所以 **mcumgr 留在 usart1，console 搬去 RTT**，一举两得（顺手把"两镜像共用控制块"也成立了）。

```dts
/ {
    rtt0: rtt-uart-0 { compatible = "segger,rtt-uart"; status = "okay"; };
    chosen { zephyr,console = &rtt0; zephyr,uart-mcumgr = &usart1; };
};
```

核对生成头：`DT_CHOSEN_zephyr_console = DT_N_S_rtt_uart_0`、`DT_CHOSEN_zephyr_uart_mcumgr = DT_N_S_soc_S_serial_40011000`。

### 4.3 bootloader 侧配置（当时的完整一版）

```conf
CONFIG_USE_SEGGER_RTT=y
CONFIG_SEGGER_RTT_SECTION_CUSTOM=y
CONFIG_SEGGER_RTT_BUFFER_SIZE_UP=1024
CONFIG_SEGGER_RTT_BUFFER_SIZE_DOWN=256
CONFIG_SEGGER_RTT_MAX_NUM_UP_BUFFERS=2
CONFIG_SEGGER_RTT_MAX_NUM_DOWN_BUFFERS=1

CONFIG_MCUBOOT_SERIAL=y
CONFIG_BOOT_SERIAL_UART=y
CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=n     # 本板当时没有 mcuboot-button0 alias
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT=6000
CONFIG_BOOT_ERASE_PROGRESSIVELY=y      # 边收边擦
CONFIG_BOOT_MGMT_ECHO=y
```

### 4.4 自己写 SMP-over-console 客户端

PyPI 上没有能用的 mcumgr 客户端，但这套协议只有两层，都写死在 `boot_serial.c` 里：

| 段 | 长度 | 说明 |
|---|---|---|
| `totlen` | 2 B 大端 | 8(SMP 头) + payload + 2(CRC)，不含自己 |
| `nmgr_hdr` | 8 B | `op(1) flags(1) len(2) group(2) seq(1) id(1)` |
| payload | `len` | CBOR，如 `{"image":0,"data":<bstr>,"len":74000,"off":0}` |
| `crc16` | 2 B 大端 | CRC-16/ITU-T（poly 0x1021、init 0），算在 `hdr+payload` 上 |

外层 base64 按 **124 字符**折行（`FRAME_MTU`），首行 `06 09`、续行 `04 14`。**CRC 不是"比对我算出的值"，而是附在包尾再整体算一遍、要求结果为 0**：

```c
crc = crc16_itu_t(CRC16_INITIAL_CRC, out, len);   /* len 含尾部两字节 */
if (crc || len <= sizeof(crc)) { return 0; }
```

命令号：`img_mgmt` 组 = 1、`state` = 0（READ）、`upload` = 1（WRITE）；应答 `nh_op` = 请求 + 1。

客户端 `tools/ota/smp_serial.py` 只用 pyserial + cbor2；`--reset` 走 pyocd 的 `SYSRESETREQ`（通用 `cortex_m` target，不需要 flash 算法）。

### 4.5 那 6 秒窗口：真正在监听的时间只有 3.5 秒

```c
rc = boot_console_init();                     /* RX 中断在这里开，早到的帧会排队 */
int timeout_in_ms = CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT;
uint32_t start = k_uptime_get_32();
/* …… boot_go() 在这里校验 74 KB，约 2.5 s …… */
timeout_in_ms -= (k_uptime_get_32() - start); /* 校验耗时从窗口里扣 */
if (timeout_in_ms <= 0) { timeout_in_ms = 1; }
boot_serial_check_start(&boot_funcs, timeout_in_ms);
```

![复位后这 6 秒里到底发生了什么](assets/serial-recovery-window.svg)

| 配置 | 名义窗口 | 实际监听 | 结果 |
|---|---|---|---|
| `TIMEOUT=3000` | 3 s | ≈0.5 s | 主机几乎必错过 |
| `TIMEOUT=6000` | 6 s | ≈3.5 s | 第一轮（+0.38 s）就收到应答 |

一旦收到第一条合法命令，`bs_entry = true` 让 `while (timeout_in_ms > 0 || bs_entry)` 恒真——**板子会一直留在 recovery**，直到你发 `reset`。这就是 upload 能慢慢传 27 秒的原因。

### 4.6 实跑证据

```text
list  -> {'images': []}                       # 空槽
upload 74000/74000 (100%)  last rsp={'rc':0,'off':74000}   27.0 s / 145 片
list  -> slot0 hash b2d38b09…（升级前是 7166c0db…）
[0:0:6.0] mcuboot: Bootloader chainload address offset: 0xc000
[0:0:6.0] mcuboot: Image version: v0.0.0
=== f411_rtt ready: v2 (1.0.0) ===
```

`chainload offset: 0xc000` 是新分区表的直接证据；横幅变版本是"串口灌进去的镜像真跑起来了"的直接证据。

### 4.7 boot 与 APP 共用同一块 RTT 控制块

不是写代码，是**把六个参数对齐**：

| 参数 | 两镜像取值 |
|---|---|
| `SEGGER_RTT_BUFFER_SIZE_UP` / `DOWN` | 1024 / 256 |
| `SEGGER_RTT_MAX_NUM_UP_BUFFERS` / `DOWN` | 2 / 1 |
| `SEGGER_RTT_SECTION_CUSTOM` / `CB_ALIGNMENT` | y / 16 |
| `USE_SEGGER_RTT` | y |

静态证据：两个 ELF 的 `_SEGGER_RTT` 都是 `20000500`（down 256 + up 1024 + CB 96，按 16 对齐）。运行时证据：同一块 CB 上先出现 `Starting bootloader` / `chainload offset: 0xc000`，紧接着出现 `uart:~$`，主机不需要重扫内存（`INIT_MODE_STRONG_CHECK` 会复用已建好的 CB）。

**诚实边界**：控制块同址、布局同构；但 `up[1]` 的数据缓冲区随镜像搬家（boot 在自己的 `.bss`，app 在自己的 `.bss`），读的一方必须按描述符走，不能把地址写死。

### 4.8 和"BOOT0 + Reset 进系统 bootloader"的区别

这两个入口长得像（都是"按住某个东西复位"），但负责收包和写 flash 的执行者完全不同，能力也就完全不同。先把这件事分清楚，后面所有判据才站得住。

| | BOOT0 + Reset（STM32 系统 bootloader） | PA0 + Reset（本篇方案：MCUboot serial recovery） |
|---|---|---|
| 谁在跑 | 芯片 ROM（0x1FFF0000），自己的代码不参与 | flash 里的 MCUboot（0x08000000，42 KB） |
| 怎么判定进入 | 复位瞬间硬件采样 BOOT0 电平 | MCUboot 自己读 PA0，`DETECT_DELAY=30 ms` 连续采样去抖 |
| 走哪根线 | USART1（常见 8E1 + 自动波特率）或 USB DFU | 同一根 USB 虚拟串口 COM10，115200 8N1 |
| 协议 / 工具 | STM32 专有命令（CubeProgrammer、stm32flash） | SMP/mcumgr over console（本篇自写 `smp_serial.py`） |
| 能写哪 | 任意地址，典型是整片擦除后再写 | 只写 slot0（0x0C0000，464 K），boot 区不碰 |
| 写完怎么验 | 读回逐字节比对 | ECDSA P-256 签名 + hash + 版本号；验不过不跳转 |
| 有没有"升级"概念 | 没有：不知道版本、没有升级包、没有"失败保留旧固件" | 有：`list` 报版本/hash，`upload` 覆盖写，包是 75,612 B 签名镜像 |
| 兜底能力 | 强：只要 ROM 还在，固件写崩也能救 | 依赖 bootloader 自身完好；按键坏了只能 DAP-Link 直烧 |

三处本质差别：

1. **裸写 vs 验签**。ROM bootloader 不具备密码学能力，收到什么写什么；MCUboot 先算 hash 再用编进去的公钥验签，这就是"上传成功 ≠ 升级成功"的来源。
2. **整片擦 vs 单分区写**。用 BOOT0 灌固件通常会 mass erase，把 0x08000000 的 bootloader 一起清掉，所以每次得烧两个 hex；本篇只动 slot0，bootloader 与公钥原地保留，才能反复 OTA 而不再碰 DAP-Link。
3. **硬件强制 vs 软件判定**。BOOT0 是复位瞬间的电平，永远可用；PA0 是 bootloader 起来之后读的 GPIO，能去抖、能和别的功能共用一颗键，但前提是 bootloader 没坏。

结论性口径：**BOOT0 留作最后兜底（救砖），MCUboot 的按键入口承担日常升级**。两者不冲突，本篇做的是把后者铺通——它解决的是"安全、可验证、不整片擦地换版本"，而前者只解决"能不能把字节写进芯片"。

---

## 5. 呼吸灯与 shell：两条容易误判的坑

### 5.1 "烧完 v2 灯不呼吸了" —— 不是 bug，是跑错了 app

`f411_breath` 才有 PWM，`f411_rtt` 是为验证"RTT 能当串口"新建的最小 app。另外别被 `&timers4 { status = "disabled"; }` 骗了：**PC13 没有任何 TIMx 通道**（只复用给 RTC/TAMP），`f411_breath` 从一开始就是软件 PWM。判据永远是"这颗引脚有没有定时器通道"，不是配置文件写了什么。

搬回来的做法：独立线程 + 优先级 6（低于 shell/hb 的 5），`k_busy_wait` 切占空比；`led breath|on|off` 与 PWM 交接引脚（PC13 ACTIVE_LOW，逻辑 1 = 引脚低 = 亮）。

### 5.2 PWM 线程把 shell 饿死了

| 线程 | 优先级 |
|---|---|
| shell | **14**（默认 `K_LOWEST_APPLICATION_THREAD_PRIO`） |
| hb | 5 |
| breath | 6（1 kHz 忙等，整帧不让 CPU） |

`k_busy_wait` 不触发调度，优先级 6 一进循环，14 就永远排不上。现象极误导：日志照刷、灯照呼吸、只有命令没反应。修法不是降 PWM 优先级，而是把 shell 提到上面：

```conf
CONFIG_SHELL_THREAD_PRIORITY_OVERRIDE=y
CONFIG_SHELL_THREAD_PRIORITY=4
```

v2→v4 体积：payload 74,000 → 75,036 → 75,032 B；签名包 74,000 → 75,076 → 75,072 B；全程走 serial recovery 升级。

### 5.3 用调试器"看"波形：先算采样周期

第一次读 `GPIOC->ODR` 连读 20 次完全相同 → 两个坑叠加：运行中逐字节读会拿到陈旧值（**要停核再读**）；20 ms 间隔正好是 1 kHz 的 20 个整帧 → **永远落在同一相位**。

正确做法（`.work/led_halt_probe.py`）：随机延时 0.5–8 ms → `halt` → 读 `ODR` bit13 → `resume`，每个快照是波形上的随机相位点。

![halt 快照取相位](assets/breath-halt-sampling.svg)

```text
snapshot 0  ODR=0x00002000  bit13=1 灭
snapshot 1  ODR=0x00000000  bit13=0 亮
… 7 亮 13 灭 ≈ 35% 平均占空比 → 引脚真在 1 kHz 上翻转
```

---

## 6. 收口三步：按键入口、raw 帧、ECDSA 签名

### 6.1 按键入口是配出来的，窗口是可以砍的

```dts
/ { aliases { sw0 = &user_button; mcuboot-button0 = &user_button; }; };
```

只要 `BOOT_SERIAL_ENTRANCE_GPIO=y`，`io.c` 就要求 `mcuboot-button0` 这个 alias 存在，否则编译期 `#error`（漏配会当场报，不会悄悄退化成"只能等窗口"）。

```conf
CONFIG_GPIO=y
CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=y
CONFIG_BOOT_SERIAL_DETECT_DELAY=30      # ms 去抖，别写 0
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT=1000
```

四档语义：

| 配置 | 正常上电 | 适用 |
|---|---|---|
| `WAIT=y, 6000` | 先监听 6 s | 最早的台架 |
| `WAIT=y, 1000` | 先监听 1 s | 台架 + 自动复位灌包 |
| **`WAIT=n` + `ENTRANCE=y`** | 只按键时监听，否则直接跳应用，**0.256 s** | 出货 |
| `WAIT=n` + `ENTRANCE=n` | 永远进不去 | 别这么配 |

体积：40,952 → **40,832 B**（窗口那条 inactivity 路径被编掉，−120 B）。2026-11-27 在单槽最终形态上再测：台架 42,196 B → 出货 **42,068 B**（同样 −128 B）。

### 6.2 raw 帧：27.0 s → 15.0 s 的唯一杠杆是"减少片数"

![启动延迟与上传耗时两组对照](assets/boot-latency-and-upload.svg)

| 项 | base64 版 | raw 版 |
|---|---|---|
| 每片载荷 | 512 B（base64 4/3 税） | 900 B（`MAX_RECEIVE_SIZE=1024` − 8 B SMP 头 − CBOR 头） |
| 片数 | 147 | 84 |
| 总耗时 | 27.0 s（2.7 KB/s） | **15.0 s（5.0 KB/s）** |

每片一次往返 ≈ 180 ms 是固定成本，提速只能减片数；再往上加就要动 `MAX_RECEIVE_SIZE`（吃 RAM）。

> **2026-11-26 单槽复测（推翻上面的 raw 结论范围）**：raw 是在**双槽**那一版验的 15 s。
> 回到单槽后 raw 大帧在这块 DAP-Link VCP 上会被打碎 —— 加诊断日志看到 MCUboot 收到的是
> `op=0 len=0 grp=0 id=0 got=8` 的全零帧头，只有**第一片**能完整落地（`rc=0, off=64`），
> 第二片起一律 `rc=8`。同一套客户端换成 base64（`RAW_PROTOCOL` 关掉）后一次跑完：
> **75,612 B / 512 B 片 / 36.7 s，全部 rc=0**。所以当前固件用 base64，raw 只作为"双槽那版的历史结论"保留。

### 6.3 ECDSA P-256：换的是"拿什么验签"

```conf
SB_CONFIG_BOOT_SIGNATURE_TYPE_ECDSA_P256=y
```

TLV 从只有 SHA256（area `0x28`）变成 SHA256 + KEYHASH + ECDSASIG（area `0x97`）；`img_size` 都是 `0x12118`。反证：旧镜像用新 key 验签 → `imgtool verify` 报 `No signature found for the given key`，上板则是 `Unable to find bootable image`。

**`root-ec-p256.pem` 是 demo 私钥，出货必须换。**

---

## 7. 出货档的 0.256 s：怎么测出来的

### 7.1 为什么不能靠串口掐表

应用会立刻重写同一块 `0x20000500` 控制块。MCUboot 一跳进应用，`up[1]` 的写指针就被应用接过去了。可行办法只有一个：**复位后极短延时 halt，抢在跳转前读 MCUboot 自己的 `up[1]`**。

| halt 延时 | 读到的东西 |
|---|---|
| 136 / 140 ms | 只有 `Starting bootloader` |
| **142 / 144 ms** | `[0:0:0.256] Bootloader chainload address offset: 0xc000` + `[0:0:0.257] Image version: v0.0.0` |
| 146 ms 起 | 已是应用横幅 |

脚本：`.work/boot_timing_snap.py`（粗扫 6–200 ms）、`.work/boot_timing_fine2.py`（细扫 136–150 ms）。

### 7.2 三档对照

| 配置 | 跳到应用 |
|---|---|
| `WAIT=y, 6000` | `[0:0:6.000]` |
| `WAIT=y, 1000` | `[0:0:1.000]` |
| **`WAIT=n`** | **`[0:0:0.256]`** |

0.256 s 不是"剩下的窗口"，是**固定成本**：EC 验签 + serial 初始化 + RTT 起来。窗口砍到 0 也只能到这儿。

**2026-11-27 在 v1.3.0 上复测（sysbuild8，bootloader 42,068 B）**：三次复位快照一致 —— `[0:0:0.258] Bootloader chainload address offset: 0xc000`、`[0:0:0.258] Image version: v1.3.0`、`[0:0:0.259] Jumping to the first image slot`。脚本 `.work/boot_latency.py 0.35 0.5 0.8`（复位后短延时 halt，抢读 MCUboot 自己的 `up[0]`）。

### 7.3 反证：这个配置下只能按键进

```text
PS> python tools\ota\smp_serial.py --port COM10 --timeout 0.8 --retry 15 --raw list --reset
reset via pyocd ...
list -> None
```

`list -> None` 就是"窗口不存在"的证据。

2026-11-27 在 v1.3.0 出货档上复现同一结果（`--timeout 0.8 --retry 15 list --reset` → `list -> None`），应用照常跑（`hb tick=1`、`breath avg≈1005 µs`）。要 OTA 只有一个入口：**按住 KEY(PA0) 再复位**，松手前进 recovery；这一条要在板子上用手验（软件侧无法代按），代码路径就是 §6.1 的 `mcuboot-button0` + `DETECT_DELAY=30`。

---

## 8. 双槽：三条配置、两处必须开、以及它为什么落不了

### 8.1 怎么配（如果以后换板子，这套照抄）

![板级 dts 自带的那套五段布局（双槽 + scratch），单槽时要整块删掉重建](assets/f411-flash-map.svg)

```dts
boot_partition:    partition@0     { reg = <0x0     0xc000>; };
slot0_partition:   partition@20000 { reg = <0x20000 0x20000>; };  /* image-0 */
slot1_partition:   partition@40000 { reg = <0x40000 0x20000>; };  /* image-1 */
scratch_partition: partition@60000 { reg = <0x60000 0x20000>; };  /* image-scratch */
```

```conf
SB_CONFIG_BOOTLOADER_MCUBOOT=y
SB_CONFIG_MCUBOOT_MODE_SWAP_SCRATCH=y     # 不是 SWAP_USING_SCRATCH，写错是 undefined symbol
SB_CONFIG_BOOT_SIGNATURE_TYPE_ECDSA_P256=y

CONFIG_MCUBOOT_SERIAL_DIRECT_IMAGE_UPLOAD=y   # 没有它，上传一律写 primary
CONFIG_BOOT_SERIAL_IMG_GRP_IMAGE_STATE=y      # 没有它，image state 回 ENOTSUP(8)
```

`image_id` 映射：**0/1 → slot0，2 → slot1**。

**一个必须保留的上游 bugfix**：`WAIT_FOR_DFU` 与 `SWAP_USING_SCRATCH` 同开时，`boot/zephyr/main.c` 里 `timeout_in_ms`/`start` 声明在 `if (has_upgrade)` 块内、使用点在块外，编译不过。把声明提到函数作用域、块内只留赋值，`start` 初始化 0 即可。

### 8.2 客户端怎么用

```powershell
# 上传到 secondary：--image 2 是关键
python tools\ota\smp_serial.py --port COM10 --timeout 0.8 --retry 15 --raw upload `
  --bin ...\sysbuild6\f411_rtt\zephyr\zephyr.signed.bin --chunk 900 --image 2 --reset

# 标"待升级"（test：换一次，不确认就回滚）
python tools\ota\smp_serial.py --port COM10 --raw state --slot 1 --reset

# 确认当前镜像（永久生效）
python tools\ota\smp_serial.py --port COM10 --raw state --confirm --reset
```

`state` 只有一条语义要记：**带 hash = 标 test；不带 hash + `--confirm` = 确认当前**。

### 8.3 三张证据说明它为什么落不了

**证据一（写入是好的）**——只发首片、不发完（`len=200`、只写 64 B）：

```text
rsp after 3.68s: {rc:0, off:64}
0x08040000: 00000000 00000000 …          # 数据真进了 slot1
```

**证据二（最后一片自毁）**——同一份发完（`curr_off == img_size`），应答仍是 `{rc:0, off:64}`，但 flash 回到 `ffffffff`。因为收尾会擦 trailer 所在扇区：

```c
if (curr_off == img_size) {
    off_t start = flash_sector_get_off(&status_sector);
    erase_range(fap, start, start);      /* 128 KB 槽 = 1 个扇区 → 整个槽被擦 */
}
```

**证据三（首片 5.7 s）**——`off==0` 时 `boot_scramble_region()` 把整槽 128 KB 写一遍：

```text
first byte at +5743 ms
```

这也解释了所有 `rc=3`：客户端单片超时 6.0 s 刚好擦边，一超时就重发，重发的 `off=0` 又重置 `curr_off`，状态机错位后 CBOR 解码失败 → `MGMT_ERR_EINVAL(3)`，且这条路径不打日志。**修法：首片超时给 20 s，超时不要立刻重发。**

### 8.4 几何算账

| 方案 | 容量需求 | 512 KB 板上 |
|---|---|---|
| 双槽 128 K（各 1 扇区） | 2×128 K + boot 48 K | 放得下，但 trailer 与镜像同扇区 → 必然自毁 |
| 双槽 256 K（各 2 扇区） | 2×256 K + 48 K = **560 K** | **超了** |
| 双槽 + scratch | 再 +128 K | 更不够 |
| 单槽 464 K（现状） | 48 K + 464 K | ✅ 可行，无回滚 |

**结论：512 KB / 128 KB 扇区的 F411，MCUboot 的双槽 swap 算不出来**，不是调参能救的。

### 8.5 三条出路

1. **回到单槽 overwrite**（48 K/464 K）：能跑、能 OTA、无回滚。
2. **换更大 flash 或均匀小扇区的 MCU**：双槽 + scratch 一次落地，swap/回滚/确认都能真跑。
3. 试 **`SWAP_USING_OFFSET` + `MCUBOOT_LOGICAL_SECTOR_SIZE=16K`**（EXPERIMENTAL）：设计上就是"每槽偏移一个扇区"，但逻辑扇区小于物理扇区时擦除粒度仍受物理扇区约束，很可能踩同一个坑。

---

## 9. 命令速查（这一篇所有能敲的东西）

```powershell
# 环境（每条 west 命令都要，用户级变量里那条失效模块别去改）
$env:EXTRA_ZEPHYR_MODULES="$PWD\kharon-boards;$PWD\elab-app-common"
$env:CMAKE_BUILD_PARALLEL_LEVEL="2"

# 构建（sysbuild）：两个目录 = 两档，互不覆盖
#   sysbuild7 = 台架档（WAIT_FOR_DFU=y + 6000），做 OTA 用这个
#   sysbuild8 = 出货档（WAIT_FOR_DFU=n），上电 0.258 s 进应用
west build -d build\stm32f4\f411_rtt\sysbuild7 -b blackpill_f411ce applications\stm32f4\f411_rtt --sysbuild
west build -d build\stm32f4\f411_rtt\sysbuild8 -b blackpill_f411ce applications\stm32f4\f411_rtt --sysbuild

# 切档：只动 applications\stm32f4\f411_rtt\sysbuild\mcuboot.conf 里这两行，再重编 bootloader
#   台架：CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y  + CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT=6000
#   出货：CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=n  （TIMEOUT 那行要注释掉，依赖不满足会掉值）

# 烧录：优先 west（venv 里必须有 west）；失效时用 openocd 直烧
& "...\kharon-ide\.deps\venv\Scripts\python.exe" -m pip install west
C:\Users\xiao1\zephyr-sdk-1.0.1\hosttools\openocd\bin\openocd.exe `
  -f tools\openocd\stm32f4-dap.cfg -c "program {<绝对路径 zephyr.signed.hex>} verify reset exit"

# 客户端（list / upload）—— 单槽当前用 base64，chunk 512；bin 取自台架档 sysbuild7
python tools\ota\smp_serial.py --port COM10 --timeout 0.5 --retry 20 list --reset
python tools\ota\smp_serial.py --port COM10 --timeout 0.5 --retry 20 upload `
  --bin build\stm32f4\f411_rtt\sysbuild7\f411_rtt\zephyr\zephyr.signed.bin --chunk 512 --reset
# 板上是出货档时：先按住 KEY(PA0) 再复位，松手后立刻跑上面两条；不按 = list -> None（预期）
# 救砖兜底（bootloader 被冲掉 / 按键坏了）：BOOT0 拉高再复位 → 进 ROM 系统 bootloader，
#   用 CubeProgrammer/stm32flash 把 boot 与 app 两个 hex 一起烧回去（区别见 §4.8）

# 看 MCUboot 日志（halts 后按通道路 pBuffer 读）
python .work\dump_upt.py
# 抢启动期日志（延时 halt）
python .work\boot_timing_fine2.py
# 抓 UART 原始字节（判断帧错位还是真 rc）
python .work\uart_sniff2.py COM10 real 2

# 核对：控制块同址
& "...\arm-zephyr-eabi-nm.exe" build\...\mcuboot\zephyr\zephyr.elf | Select-String "_SEGGER_RTT$"
```

判据三条：
- **应用起没起**：RTT 控制块里有 `SEGGER RTT` 魔数。
- **分区对不对**：日志里 `chainload address offset: 0xc000`（单槽）或 `0x20000`（新双槽布局）。
- **双槽卡在哪**：发完最后一片后 `flash 0x08040000` 是 `00…` 还是 `ff…`；`ff` 就是撞上了 §8.3 的几何坑。

---

## 10. 坑总表（去重后 21 条，按"会浪费多久"排）

| # | 现象 | 根因 | 处理 |
|---|---|---|---|
| 1 | 每条 west 命令都报模块路径不存在 | 用户级 `EXTRA_ZEPHYR_MODULES` 含已删除的 `elab-wifi-portal` | 会话内覆盖为两个有效模块 |
| 2 | `west flash` 说成功但板子没变 | 它先重建，venv 里 `import west` 失败 | venv 装 west，或 openocd 直烧 |
| 3 | 应用链接到 `0x08000000`，跳过去就挂 | 缺 `chosen zephyr,code-partition` | overlay 里补 |
| 4 | 烧 `zephyr.hex` 后 `Image in the primary slot is not valid!` | 裸 hex 没有 TLV | 烧 `zephyr.signed.hex` |
| 5 | 上传把正在跑的镜像冲了 | 没开 `DIRECT_IMAGE_UPLOAD`，一律写 primary | 开它 + `--image 2` |
| 6 | `state` 回 `rc=8` | `IMG_GRP_IMAGE_STATE` 没编进去 | 显式 `=y` |
| 7 | `rc=3` 且日志一行没有 | 首片 5.7 s > 客户端 6 s 超时，重发打乱 `curr_off` | 首片超时 20 s、别重发 |
| 8 | 窗口明明 3 s 却一次都收不到 | `TIMEOUT` 是总预算，校验先吃掉 2.5 s | 台架给 6000（或 3000 且接受更短） |
| 9 | `SWAP_USING_SCRATCH` 报 undefined | 名字是 `MCUBOOT_MODE_SWAP_SCRATCH` | 照 `sysbuild.conf` 抄 |
| 10 | SWAP + WAIT 同开编译失败 | `main.c` 里声明在 `if (has_upgrade)` 块内 | 提到函数作用域（bugfix 要留） |
| 11 | `VERSION` 解析报 `couldn't parse` | `Set-Content -Encoding utf8` 写了 BOM | `[IO.File]::WriteAllText(..., UTF8Encoding($false))` |
| 12 | Kconfig 报 invalid | int 值后面跟了 `#` 注释 | 注释另起一行 |
| 13 | 日志关键行丢失 | 1024 B 缓冲 + `LOG_DEFAULT_LEVEL=4` 被 flash 驱动刷屏 | 缓冲 4096、级别回 3 |
| 14 | shell 一跳就挂 | `SERIAL_SUPPORT_INTERRUPT` 是 SoC 级开关，`uart_rtt` 无 irq 实现 | `*INTERRUPT_DRIVEN=n` |
| 15 | 命令没反应但日志正常 | PWM 线程优先级 6 饿死 shell（14） | shell 提到 4 |
| 16 | 读 `ODR` 连读 20 次同值 | 运行中读陈旧 + 采样与 1 kHz 锁相 | halt 快照 + 随机延时 |
| 17 | 横幅变成 `v (单槽 overwrite)`，版本号整段消失 | `project(f411_rtt)` 没给 VERSION，CMake 的 `PROJECT_VERSION` 是空串，且编译不报错 | 改用 Zephyr 生成的 `APP_VERSION_STRING`（改版本仍只改 VERSION） |
| 18 | `upload` 30 ms 就拿到应答，rc 四处乱跳 | pyocd `target.reset()` 在这条 DAP-Link 上不生效（板子根本没重启） | `reset_and_halt()` + `resume()` |
| 19 | 单槽下 raw 上传第一片 `rc=0`、第二片起 `rc=8` | 大帧在这个 VCP 上被打碎，MCUboot 收到 8 B 全零帧头（诊断日志证实） | 单槽用 base64（`RAW_PROTOCOL` 关），chunk 512 |
| 20 | 出货档下客户端 `list -> None`，看着像板子死了 | `WAIT_FOR_DFU=n` 本来就没有窗口，应用已正常跑（RTT 里有 `hb`） | 别等窗口，按住 PA0 复位；或烧回台架档 |
| 21 | `upload` 偶尔在中间片"跳过去"，之后一路 `rc=8` | 客户端按 `len(part)` 自增，服务端 `curr_off` 没跟上（丢片/重复/乱序） | 按应答的 `off` 推进（`smp_serial.py` 2026-11-27 已改，含 3 次原地死循环保护） |

---

## 11. 现在板上是什么状态 / 下一步

板子当前是**出货档**（2026-11-27 收尾时切过去并实测）：

- 分区：48 K boot @0 + **464 K slot0 @0xC000**（单槽 overwrite），两份 overlay 字面一致。
- `sysbuild.conf`：`SINGLE_APP=y` + `ECDSA_P256=y`；双槽那套 `SWAP_SCRATCH` 已去掉。
- bootloader **42,068 B / 49,152 = 85.6%**：`WAIT_FOR_DFU=n`（无窗口，0.258 s 跳应用）+ `ENTRANCE_GPIO=y` + `DETECT_DELAY=30`（只按键进 recovery）+ `RAW_PROTOCOL` 关 + 日志缓冲 1024。
- 应用：v1.3.0，链接 0xC000，镜像 75,460 B / 签名包 75,611 B。
- 客户端：`upload()` 改成按应答 `off` 推进（首片短超时密重发保留，另加 3 次原地死循环保护）。
- MCUboot 树里三条 `UPL …` 临时诊断已清掉，只留必须的 `main.c` 作用域 bugfix。

| 环节 | 证据（2026-11-27 实测） |
|---|---|
| 启动延迟 | `[0:0:0.258] chainload offset 0xc000` → `[0:0:0.259] Image version / Jumping`，三次快照一致 |
| 无窗口反证 | `list --reset` → `list -> None`；同时应用照常 `hb tick=1`、`breath avg≈1005 µs` |
| 一次完整 OTA | 台架档 bootloader 下：`uploaded 75612/75612`、全片 `rc=0`、**37.4 s**；中途一次 `[align] rsp off=512 覆盖本地 1024` 自动回退补齐后继续 |
| 完整性 | 上传前后 `list` hash 均为 `c7683b3f…`，复位后横幅与版本不变 |
| 两档产物 | 台架 `sysbuild7`（boot 42,196 B / 6 s 窗口，已测过 OTA）、出货 `sysbuild8`（boot 42,068 B，在板上） |

两点操作口径：

- 要 OTA：**按住 KEY(PA0) 复位**，松手后跑 §9 的 `upload` / `list`（这一步只能人工按，软件代不了；代码路径见 §6.1）。
- 要回台架：openocd 烧 `build\stm32f4\f411_rtt\sysbuild7\mcuboot\zephyr\zephyr.hex` 一条命令即可，窗口立刻回到 6 s。

下一步（都还没做，按需再动）：

1. 回滚能力：单槽没有。要 A/B 只能换板（§8.5 ②）或试 `SWAP_USING_OFFSET`（③）。
2. base64 上传 37.4 s（约 2 KB/s）想再快，只剩"减片数"或换传输；raw 在这块 VCP 上已证伪（§6.2 补记）。
3. 客户端可再加一道"上传前本地 bin 与 `list` 的 size/version 预检"，目前只比 hash。

---

## 12. 2026-12-03：recovery 从 DAP-Link 的 VCP 换成板载 USB CDC

> **这一节取代 §11 里的传输与分区部分**：串口线不再参与烧录，只留 DAP-Link 写 flash 和读 RTT。
> 一句话：**插一根 USB-C 到板子，复位后它自己枚举成 `2fe3:0004`（COM22），`list` 0.5 s 回、75,628 B 分 148 片 27.9 s 灌完、全片 `rc=0`、复位后应用照常跑。**

### 12.1 改了什么

| 项 | 改前 | 改后 |
|---|---|---|
| recovery 传输 | `CONFIG_BOOT_SERIAL_UART=y` + `chosen zephyr,uart-mcumgr = &usart1`（DAP-Link VCP） | `CONFIG_BOOT_SERIAL_CDC_ACM=y` + `&zephyr_udc0` 下挂 `cdc_acm_uart0` |
| 分区 | boot 48 K @0 / slot0 464 K @0xC000 | **boot 128 K @0 / slot0 384 K @0x20000** |
| boot 体积 | 42,068 B / 49,152 = 85.6% | **78,756 B / 131,072 = 60.1%** |
| 应用 | 链接 0xC000，75,460 B | 链接 **0x20000**，75,476 B / 393,050 = 19.2% |
| console | RTT（`rtt0`） | 不变（CDC 与 console 不能同设备，见 12.4） |
| 入口 | 按住 PA0 复位 | 不变（`WAIT_FOR_DFU=n` 出货档 / 8 s 台架档） |

配置落点：`sysbuild/mcuboot.conf`（CDC 与 VID/PID/字符串）、`sysbuild/mcuboot.overlay`（`cdc_acm_uart0` 节点 + 分区 + `code-partition`）、`boards/blackpill_f411ce.overlay`（分区那份副本）、`sysbuild/mcuboot_bench.conf`（台架档 8 s 窗口）。

### 12.2 为什么 boot 要 128 K 而不是 64 K

教科书上说 USB device 栈 8–12 KB。实测**不止**：选中 CDC ACM 后 mcuboot 从 42,068 B → **78,756 B**（+36.7 KB）。拆 ELF 看，进门的是一整串：

| 符号 | 大小 |
|---|---|
| `HAL_PCD_IRQHandler` / `USB_DevInit` / `USB_EPStartXfer` | 1.7 K / 0.9 K / 0.5 K |
| `udc_stm32_thread_handler` + `udc_stm32_driver_preinit` | 1.0 K |
| `usbd_handle_ctrl_xfer` / `usbd_thread` / `init_configuration` | 2.5 K / 0.5 K / 0.5 K |
| `usbd_cdc_acm_request` + CDC 类描述符 | 1.4 K |
| RAM 侧：`net_buf_data_cdc_acm_{rx,tx}_pool` 各 1024 B、`udc126_priv` 1,480 B | — |

结论：**64 K 装不下，128 K 才有 49 KB 余量**。128 K = sector0..4（16K×4 + 64K），正好停在 0x20000，也正好是 128 KB 扇区起点；slot0 = 0x20000..0x7FFFF = 384 K（sector5..7 三个 128K 扇区），一个字节不浪费。应用才 75 KB，384 K 足够。

### 12.3 实跑证据

```text
openocd: zephyr.hex + zephyr.signed.hex
  openocd exit=0 用时 11.0 s
  [ 0.22s] 找到 COM22 (2fe3:0004)              ← 复位后 CDC 枚举
list -> {'images': [{'slot': 0,
          'hash': b'\xa9+\x8b\xcc…', 'version': '1.3.0'}]}   ← 0.5 s 内应答
upload 75628 B, chunk=512
  upload 75628/75628 (100%)  all rc=0, 148 片
upload -> off=75628 last={'rc': 0, 'off': 75628} 用时 27.9s
list after upload -> 同一个 hash（重烧同一份镜像 → 逐字节一致）
reset -> ({'rc': 0}, b'')
```

复位后读 RTT（`tools/rtt/rtt_probe.py --addr 0x20000500 --target cortex_m`）：

```text
[00:00:21.022] f411_rtt: [hb] tick=21 up0_free=1023 up1_free=1023
[00:00:22.004] f411_rtt: [breath] duty= 113 us frame avg=1005 min=1002 max=1299 late=1
```

`hb` 在走、`breath avg≈1005 µs` —— 经 USB 灌进去的镜像真的过了 ECDSA 校验并被跳转。出货档（`WAIT=n`）复测同样是 `hb tick=30`，且**应用态完全没有 `2fe3:0004` 设备**（CDC 只在 recovery 里存在），这是"没窗口"的直接证据。

速度：75,628 B / 27.9 s ≈ **2.7 KB/s**，和原来 VCP 的 2 KB/s 同量级 —— 瓶颈仍是 base64 的 148 次往返，不是链路带宽。CDC 是二进制链路，`RAW_PROTOCOL` 在这里应该真能提速（VCP 上被打碎的结论不适用于 USB 端点），没做，留在下一步。（**已在 §13 做掉：raw 后 7.3 KB/s、116,964 B / 16.0 s。**）

### 12.4 四个必须记住的坑（都已踩过）

| 现象 | 根因 | 处理 |
|---|---|---|
| boot 链到整片 512 KB（78,756 B 落在 0x08000000，直接压住 slot0） | MCUboot 树里 `boot/zephyr/app.overlay` 本来会设 `chosen zephyr,code-partition = &boot_partition`，但 `configuration_files.cmake` 规则是"**指定了 `DTC_OVERLAY_FILE` 就不再去找配置目录的 `app.overlay`**"，而 sysbuild 把我们自己的 `mcuboot.overlay` 当 `DTC_OVERLAY_FILE` 传进去 | 在 `mcuboot.overlay` 里自己写 `zephyr,code-partition = &boot_partition`。漏了不报错，只在烧完之后"应用起不来" |
| 链接报 `undefined reference to __device_dts_ord_20`（`uart_console.c`） | `-Dmcuboot_EXTRA_CONF_FILE=<bench.conf>` 会**覆盖** sysbuild 自动注入的 `sysbuild/mcuboot.conf`，于是 `USE_SEGGER_RTT`/`UART_RTT`/`CONSOLE` 整套丢失，console 设备不存在 | 传列表：`-Dmcuboot_EXTRA_CONF_FILE=<mcuboot.conf>;<mcuboot_bench.conf>`，先基础后覆盖 |
| `openocd -c "reset run"` 报 `invalid command name "reset"` | `-c` 脚本在 `init` 之前是 config 阶段，那里没有 `reset` 命令 | `-c init -c "reset run" -c shutdown` |
| `serial.Serial` 打开报 `could not open port ''` | pyserial 在 Windows 上会先看到 USB 已枚举（vid/pid 有了），但 usbser 还没绑上、`p.device` 仍是空串 | 找口时要求 `p.device` 非空再开；实测枚举 0.2–0.44 s、拿到 COM 名再慢 100–300 ms |

另外两条环境坑：`cc1.exe: out of memory` 与 `kconfig.py MemoryError` 都不是代码问题，是宿主机提交内存打满（62.7 GB 上限），并行度 4 → 2 → 1、或重启后即恢复。

### 12.5 边界与下一步

- **仍是"烧录 + 日志"，不是断点调试**：断点/单步还得 SWD（nRF 也一样）。日志走 RTT 需要 DAP-Link；要做到"一根 USB 线连日志"，得让**应用**在常态下也枚举一个 CDC 当 console（recovery 与 console 不能同时占同一个 CDC 实例，`DEVICE_DT_GET_ONE` 只允许一个），这是下一阶段的事。
- **入口还能更像 nRF**：现在是"按住 KEY(PA0) 复位"。nRF 那套是应用侧触发重启进 bootloader（1200-baud touch / DFU 按钮）。应用里写个 magic + `sys_reboot` 是最省事的等价物。
- **常驻 recovery 也能做**：`CONFIG_BOOT_SERIAL_NO_APPLICATION=y` + 槽是空的 → 上电直接停在 recovery，适合"没有 app 的新板子第一次灌"。
- 回滚能力仍然没有（单槽，§8 已论证 512 KB 做不出双槽）。

## 13. 2026-12-03（续）：raw 协议 + 应用侧 CDC console —— 一根线的"烧录 + 看日志"闭环

§12 收尾时留了两个尾巴：**日志还要靠 RTT（要插探针）**、**速度 2.7 KB/s**。这一节把两个都办了，并且给出一条容易被忽略的边界：**RTT 本来就不走 USB**。

### 13.1 改了什么

| 位置 | 改动 | 效果 |
|---|---|---|
| `sysbuild/mcuboot.conf` | `CONFIG_BOOT_SERIAL_RAW_PROTOCOL=y`、`CONFIG_BOOT_SERIAL_MAX_RECEIVE_SIZE=1024` | 线上退化成"8 B SMP 头 + payload"，去掉 base64 的 4/3 膨胀、124 字符折行、2 B CRC、2 B totlen；boot 体积反降到 **77,684 B / 131,072 = 59.27 %** |
| `boards/blackpill_f411ce.overlay` | `zephyr,console` 与 `zephyr,shell-uart` 同指 `cdc_acm_uart0`，`&usbotg_fs` 恢复 `okay`，删掉 `disabled` | 应用常态枚举 CDC，日志和 shell 都在这根线上 |
| `prj.conf` | `USBD_CDC_ACM_CLASS` / `CDC_ACM_SERIAL_INITIALIZE_AT_BOOT` / VID `0x2fe3` PID `0x0005` / `LOG_BACKEND_UART=y`，shell 用轮询后端 | 一根线看日志 + 敲命令；RTT 仍保留为第二份日志（`LOG_BACKEND_RTT` up[1]） |
| `tools/ota/smp_serial.py` | raw 帧的构造/解析、`_read_raw(expect_seq=…)` 按 `hdr[6]` 配对、seq 每逻辑请求只加一次、**删掉"发前 reset_input_buffer()"** | 见 §13.2、§13.4 |
| `.work/f411_usbcdc_run.py` | `--raw`、`mode` 打印 | 一键 `flash/probe/list/upload` |

应用体积：**116,812 B / 393,050 = 29.72 %**，RAM 26,248 B；signed bin **116,964 B**（比 §12 的 75,628 B 大了 55 %，因为多了 USB 栈 + shell）。

### 13.2 raw 协议的两个"脾气"

1. **没有 CRC**。非 raw 分支靠 `crc16` 判帧，raw 只有 `nh_len`，帧与帧之间靠 `RAW_PROTOCOL_INPUT_TIMEOUT`（默认 3000 ms）兜底半包。所以**客户端必须自己做应答配对**，不能"读到一帧就当成本次的回包"。
2. **`nh_seq` 会原样回传**（`boot_serial.c:1632 bs_hdr = hdr` 之后只改 `nh_op/nh_flags/nh_len/nh_group`）。所以 `hdr[6]` 是唯一可靠的配对钥匙 —— 重发/擦除超时会让设备多吐应答，不校验 seq 就会"每片读到上一片的回包"，现象是每片都打印 `[align] rsp off=X 覆盖本地 X+512`，速度掉一半、写指针永远落后一片。

### 13.3 实测（台架档 8 s 窗口，`2fe3:0004`）

```text
list -> {'images': [{'slot': 0, 'hash': …, 'version': '1.3.0'}]}
upload 116964 B, chunk=512   →  off=116964  last={'rc':0,'off':116964}  用时 16.0 s
list after upload           →  slot0 hash 与上传前完全一致
```

| 档位 | 片数 | 墙钟 | 每片 | 有效字节率 |
|---|---|---|---|---|
| base64（§12，75,628 B） | 148 | 27.9 s | 188 ms | 2.7 KB/s |
| **raw，512 B 片（116,964 B）** | **228** | **16.0 s** | **53.5 ms** | **7.3 KB/s** |
| raw，960 B 片 | 122 | 15.5 s | 95 ms | 7.5 KB/s |

结论：**512 B/片是甜点**。把片抬到 1024 帧上限并不能更快 —— 见 §13.5，瓶颈是"每字节"而不是"每片"。

校验：上传前后 `list` 的 slot0 hash 一致；复位后应用横幅仍是 `v1.3.0`（同版本重灌，所以这次看不到版本变化 —— 要看"横幅版本变化"，得换一个 `CONFIG_..._VERSION` 不同的 signed bin 再灌一次）。

### 13.4 首片为什么是 3.7 s：`off=0` 会整槽擦

`img_mgmt` 收到 `off == 0` 就把整个 slot 擦一遍 —— F411 上是 3 个 128 KB 扇区，实测 **3,736 ms** 才回包。

这条把旧客户端坑惨了：原来首片用 `timeout=0.5` 的短超时密重发 30 次，每次都在擦除中途放弃、还**在发前 `reset_input_buffer()`** 把真正迟到的应答 purge 掉 → `upload -> off=0 last=None 用时 111.8s`（30 × 3.7 s），看起来像"链路死了"。

修法两条，都必须：
- 首片给 **8 s** 超时（盖住 3.7 s 擦除），重试 4 次；
- **删掉发前的 `reset_input_buffer()`**：过期应答交给 seq 配对丢掉，半包交给设备侧 3 s 超时丢掉。Windows 的 usbser 上 `PurgeComm` 还会打断读管道，属于自伤。

### 13.5 管道天花板：约 10.8 KB/s（这条要记住）

用不碰 flash 的 `echo` 做对照（同样 512 B payload）：

| 测法 | 结果 |
|---|---|
| 20 次 512 B echo，串行一问一答 | 中位 **43.4 ms**，均值 44.1 ms（最小 43.2 / 最大 58.2） |
| 20 条连发不读 | 光 write+flush 就 869 ms → 也是 43 ms 一条 |
| 20 条连发 + 后台线程边写边读 | 20/20 全收，873 ms → **43.7 ms 一片**，一点没变快 |

线性拟合（512 B → 53.5 ms、960 B → 95 ms）：**≈ 6 ms 固定 + 0.093 ms/字节 ≈ 10.8 KB/s**。也就是说 43 ms 里绝大部分是"字节搬得慢"，不是往返延迟 —— 所以流水线、加大片、并发读写都救不了。

对照：同样 512 B 走 flash 的 upload 是 53.5 ms，比 echo 只多 10 ms —— **flash 不是瓶颈，CDC 管道才是**。

候选机理（未逐个验证，留给下一步）：`usbd_cdc_acm.c` 的 RX 是一条 net_buf 一个 64 B 包 + `k_work` 调度，`uart_fifo_read` 又要逐字节 `net_buf_pull_u8`；`CONFIG_USBD_CDC_ACM_TX_DELAY_MS` 默认 100 ms（只在 `echo_mitigated` 时才用 1 ms 调度）。要再快，得动固件：`CONFIG_USBD_CDC_ACM_WORKQUEUE=y` + 合适的优先级、`zephyr,cdc-acm-uart` 的 `rx-fifo-size`、以及 bootloader 侧一次性多读几个 fragment。**不是客户端能解的问题**。

### 13.6 应用侧 console：一根线能看到什么

判据与实测（不插探针，只插 USB）：

```text
[ 5.88s] 找到 COM23 (2fe3:0005 F411 app console)
*** Booting Zephyr OS build 25851fa15cdc ***
uart:~$ === f411_rtt ready: v1.3.0 (单槽 overwrite) ===
[00:00:01.013,000] <inf> f411_rtt: [hb] tick=1 up0_free=0 up1_free=412
[00:00:02.013,000] <inf> f411_rtt: [breath] duty= 778 us frame avg=1006 min=1002 max=1569 late=5
```

`stat` / `info` / `kernel version` 都有回包；`kernel thread list` 直接列出线程、优先级、栈占用：

```text
 0x20000c50 hb_tid      priority: 5  state: sleeping  stack 1024, unused 220, usage 804 / 1024 (78 %)
 0x20000b88 breath_tid  priority: 6  state: queued    stack 1024, unused 164, usage 860 / 1024 (83 %)
 0x20000e88 usbd        priority: -8 state: pending   stack 1024, unused 272, usage 752 / 1024 (73 %)
*0x20000d28 shell_uart  priority: 4  state: queued    stack 3072, unused 2140, usage 932 / 3072 (30 %)
 0x20001440 usb@50000000 priority: -8 state: pending  stack 512,  unused 268, usage 244 / 512  (47 %)
 0x200017d8 sysworkq    priority: -1 state: pending   stack 1024, unused 788, usage 236 / 1024 (23 %)
```

也就是说，"调试"在**一根线**下能拿到：启动横幅、运行日志、shell、任务/栈/优先级、复位/重灌（后者仍要 `dfu` 入口或按键）。断点单步依旧要 SWD —— nRF 也一样，这不是缺口。

**为什么 RTT 不算"一根线"**：RTT 是调试器经 SWD 去读目标 RAM 里的环形缓冲（`0x20000500`），链路是 SWD 不是 USB。所以"一根线看日志"必须让固件自己往 USB 写 —— 这正是 §13.1 里把 console 搬到 `cdc_acm_uart0` 的原因。recovery 和 console 不能共用同一个 CDC 实例（`DEVICE_DT_GET_ONE` 只允许一个），所以分成两个 VID/PID：`2fe3:0004`（只在 recovery 出现）/ `2fe3:0005`（只在应用出现），扫口不会撞。

### 13.7 这一轮**没做**的（明确边界，别当成已完成）

- **崩溃现场**：需要 `CONFIG_KERNEL_SHELL_PANIC_CMD=y` 才有 `kernel panic`，本轮没开、也没实跑。触发它等于强制重启板子，这种破坏性验证不在本轮台架上做。
- **软入口 `dfu`**：**已上板验证（2026-12-03）**，三条判据全 PASS（见 §13.9）。
- **1200-bps touch**：本 USB 栈的 `cdc_acm_line_ctrl_set(BAUD_RATE)` 直接 `return 0`（`usbd_cdc_acm.c:1182`），做不了；nRF 的等价物就是上一条的软入口。
- **stock `samples/subsys/usb/console`**：不做。它会擦掉 `0x08000000` 的 mcuboot，而它能证明的"USB CDC 通路成立"已被应用 console 证明（§13.6），性价比为零。
- **kharon-ide 的 `run --steps flash` 走 USB**：还没接。客户端能力已经齐（按 VID/PID 扫口、raw 上传、8 s 首片超时），差的是把 `flash` 步骤从 openocd 换成 `smp_serial` + 一条进 recovery 的路径。
- **出货档重建**：`build\…\usbcdc` 还是旧 app（RTT-only），raw + console 只在台架档 `usbcdc_console_bench` 里验过。要出货，`-p always` 重跑一次（命令见 §9），台架档才带 `WAIT_FOR_DFU=y`。

### 13.8 这一轮的命令速查

```powershell
# 台架档重建（raw boot + CDC console app）
$mc = "$PWD\zephyr-workspace\applications\stm32f4\f411_rtt\sysbuild\mcuboot.conf"
$bn = "$PWD\zephyr-workspace\applications\stm32f4\f411_rtt\sysbuild\mcuboot_bench.conf"
west build -p always -d build\stm32f4\f411_rtt\usbcdc_console_bench -b blackpill_f411ce `
  applications\stm32f4\f411_rtt --sysbuild -- "-Dmcuboot_EXTRA_CONF_FILE=$mc;$bn"

# 烧（boot + signed app）→ 自动进 recovery 窗口 → list
python .work\f411_usbcdc_run.py flash --boot-hex <…>\mcuboot\zephyr\zephyr.hex `
  --app-hex <…>\f411_rtt\zephyr\zephyr.signed.hex --raw

# 灌固件（raw，512 B 片；首片 3.7 s 是整槽擦，别当超时）
python .work\f411_usbcdc_run.py upload --bin <…>\zephyr.signed.bin --chunk 512 --raw --timeout 3

# 一根线看日志 + 敲命令（应用态 2fe3:0005）
python .work\f411_app_console_test.py --read 3 --cmd "kernel thread list"
```

### 13.9 软入口 `dfu`：已上板验证（2026-12-03）

**目标**：把这套从"拔插一次 USB / 按一下 KEY"变成"shell 里敲一条命令"，即 nRF 那种
"应用侧触发进 DFU"的等价物（1200-bps touch 在本栈做不了，§13.7）。

**链路**（三段都要对，缺一段就是静默失效）：

| 段 | 实现 | 位置 |
|---|---|---|
| 存储 | RAM 最顶上 64 B 从 `sram0` 挖出，`zephyr,memory-region = "RetainedMem"` + `zephyr,retained-ram` + `zephyr,retention`（prefix `04 fa` + 1 B 校验），`chosen zephyr,boot-mode = &retention0` | `sysbuild/mcuboot.overlay`、`boards/blackpill_f411ce.overlay`（两份逐字相同） |
| 应用侧 | `dfu` → `bootmode_set(BOOT_MODE_TYPE_BOOTLOADER)` → 失败**不复位**（避免"什么都没发生还丢了运行态"）→ 200 ms 后 `sys_reboot` | `src/main.c` |
| bootloader | `main.c:392` → `io_detect_boot_mode()`（`io.c:199`）→ `bootmode_clear()` + `force_boot_serial` | `CONFIG_BOOT_SERIAL_BOOT_MODE=y` |

**编译结果**（新档 `build\stm32f4\f411_rtt\usbcdc_dfu_bench`，台架档 = `WAIT_FOR_DFU=y` 8 s 窗口）：

```text
Memory region         Used Size  Region Size  %age Used
           FLASH:       79304 B       128 KB     60.50%     ← 77,684 → 79,480（+retention）→ 79,304（换 OVERWRITE 后 −176）
             RAM:       31176 B     131008 B     23.80%     ← RAM 少了 64 B（正是挖出去那块）
     RetainedMem:           0 B         64 B      0.00%     ← DT 生效的直接证据
```

**为什么没开 `BOOT_SERIAL_INACTIVITY_TIMEOUT`**：它会在"无主机连入"时定时复位 SoC；
台架档每次上电都会开窗口 → 会变成"每 N 秒复位一次"的循环。收尾仍用客户端的 SMP `reset`。

**实测（2026-12-03，三条全部成立）**：

| # | 判据 | 结果 | 证据 |
|---|---|---|---|
| 1 | 应用还能正常起（`sram0` 砍 64 B 不能撞栈/堆） | **PASS** | 烧录后 `2fe3:0005` 于 8.69 s 出；`stat` → `uptime : 21470 ms`；`kernel thread list` 有 `hb_tid/breath_tid/usbd/shell_uart/sysworkq` |
| 2 | 敲 `dfu` 后 `0005` 消失、`0004` 出现（标志跨复位活下来） | **PASS** | 回包 `dfu: boot mode -> bootloader，200 ms 后复位`；**0.57 s** 后 `2fe3:0004` 枚举 |
| 3 | `0004` 上 `list` 有回包（bootloader 按 boot mode 进 recovery） | **PASS** | `{'images':[{'slot':0,'hash':ba0aa177…d8a2,'version':'1.3.0'}]}`，0.33 s 回包 |

顺带把整包闭环也跑完：**119,031 B 灌入 16.2 s**、hash 前后一致、SMP reset 后 9.1 s 回应用、
横幅仍是 `=== f411_rtt ready: v1.3.0 (单槽 overwrite) ===`（同版本重灌，横幅不变属预期）。

一条命令跑完这三步（`.work/f411_dfu_close_loop.py`）：烧新档 → 等应用 → 敲 `dfu` → 等 `0004` → `list`，逐项 PASS/FAIL；带 `--bin` 还能顺手把整包灌进去（`--bin` 相对 cwd 解析，从 `kharon` 目录跑要给全路径）。

**崩溃现场（§20 AC-8）也已验**：`kernel panic` → `ZEPHYR FATAL ERROR 4: Kernel panic on CPU 0`、
`Current thread: 0x20000d48 (shell_uart)`、`pc 0x08030306 (cmd_kernel_panic)`、
`lr 0x08023da1 (exec_cmd)`，随后停在 `arch_system_halt`（`kernel/fatal.c:31`）。

> 两个坑，已写进 §20 §11.3/§11.5：① 本档 `CONFIG_RESET_ON_FATAL_ERROR` 是 **not set**，fatal 后
> usbd 线程已死，**CDC 上读不到任何字节**（装置仍枚举成 `0005`，端口在 ≠ 应用活着）；
> ② RTT `up[1]` 只有 1024 B，默认 `MODE_BLOCK` 在没人读时会把 fatal 那段丢掉 —— **已改成
> `CONFIG_LOG_BACKEND_RTT_MODE_OVERWRITE=y`**（两侧都改），现在 `rtt_dump` 一条命令即可，
> 不需要预先排水。栈回溯（`CONFIG_EXCEPTION_STACK_TRACE`）本次**没开**，理由见 §20 §11.5.2。

**回退**：若第 1 条就挂，直接重烧 `usbcdc_console_bench` 的 boot + signed hex（那套是已验证的），
`dfu` 功能随之消失，其余不变。

> 交给别人跑的版本见 `20-F411-USB单线闭环-交接与验收.md`：AC-0~AC-8 逐条判据、排障树 14 条、回退路径、禁止事项。


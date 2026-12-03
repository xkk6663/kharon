# 23 把 serial recovery 收成能出货的样子：按键入口、raw 帧、ECDSA 签名（双槽先算账）

> **前置**：[21-serial-recovery与共用RTT控制块](21-serial-recovery与共用RTT控制块.md)。21 章 §9 留了六条“还没做的”，这一章按优先级做掉三条（按键入口 + 窗口、raw 帧、真签名），第四条（双槽）只算账不落地，第五条（官方 mcumgr 客户端）仍然没动。
>
> **本篇实测环境**：Win11 + pwsh 7 + Zephyr 4.5.99 + SDK 1.0.1、`blackpill_f411ce`（512 KB / 128 KB）、DAP-Link VCP=`COM10`、OpenOCD；签名/验签用 MCUboot 自带的 `imgtool.py`。
>
> 一句话结论：**这三项没有一项是“加功能”，全是“改常数”**——等多久、每片多大、拿什么验签。真正值钱的认识是第 3 节那条：serial recovery 的速度上限不在波特率，在“每片一次往返”这个固定开销；所以提速的唯一杠杆是**减少片数**，而减少片数要先去掉 base64 的 4/3 税。

![这轮压下去的两个常数：启动延迟 6.0 s → 1.0 s，75 KB 上传 27.0 s → 15.0 s](assets/boot-latency-and-upload.svg)

---

## 1. 六条账，这轮做掉三条

| 21 章的说法 | 这轮的结果 | 硬证据 |
|---|---|---|
| `WAIT_FOR_DFU=6000` 让每次正常启动白等 6 秒 | ✅ **压到 1 s**，并补了按键入口 | MCUboot 自己的日志时间戳 `[0:0:6.0]` → `[0:0:1.0]` |
| raw 协议能省掉 base64 | ✅ **开了**，上传 27.0 s → 15.0 s | 同一份 75,072 B 镜像，147 片 → 84 片 |
| 签名仍是 `NONE`（只有 hash） | ✅ **换 ECDSA P-256** | 旧镜像被 boot 拒绝：`Unable to find bootable image` |
| 双槽 | ❌ **实测撞上物理几何，在这块板上落不了** | 写完 64 B 读到 `00000000`，发完最后一片读回 `ffffffff`（见 24 章 §4） |
| 官方 mcumgr 客户端 | ❌ 仍没接 | — |
| shell 输入方向（RTT 的 `down` 通道） | ❌ 仍靠注入脚本 | — |

这三条的共同点：**它们都是 `sysbuild.conf` / `mcuboot.conf` 里的开关，代码一行没改**（客户端那侧只加了 `--raw`）。这也解释了为什么 21 章会把它们留到最后——功能已经通了，剩下的全是“这块板子要拿去出货吗”的问题。

---

## 2. 开机那 1 秒：6.0 s → 1.0 s

### 2.1 MCUboot 的按键入口是写死的，不是配出来的

去翻 `bootloader/mcuboot/boot/zephyr/io.c`，入口那条路的开头是这样的：

```c
#if DT_NODE_EXISTS(DT_ALIAS(mcuboot_button0))
static const struct gpio_dt_spec button0 =
        GPIO_DT_SPEC_GET(DT_ALIAS(mcuboot_button0), gpios);
...
#else
#error "No button to detect serial recovery; disable MCUBOOT_SERIAL or provide a mcuboot-button0 alias"
#endif
```

也就是说：**只要 `CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=y`，板上就必须存在 `mcuboot-button0` 这个 DT alias，否则编译期直接 `#error`**。这不是运行时才发现的问题，这是好事——漏配会在编译时报出来，不会悄悄退化成“只能用窗口进”。

板级 dts 里现成有个按键节点（`zephyr/boards/weact/blackpill_f411ce/blackpill_f411ce.dts`）：

```dts
/ {
    buttons {
        user_button: button {
            gpios = <&gpioa 0 (GPIO_ACTIVE_LOW | GPIO_PULL_UP)>;
            ...
        };
    };
    aliases { sw0 = &user_button; };
};
```

PA0、按下接地、内部上拉——正好是 MCUboot 想要的那种“按住进入”的输入。所以在 `sysbuild/mcuboot.overlay` 里补一行就够了：

```dts
/ {
    aliases {
        sw0 = &user_button;
        mcuboot-button0 = &user_button;   /* MCUboot 的 io.c 认这个别名 */
    };
};
```

配置侧（`sysbuild/mcuboot.conf`）：

```conf
CONFIG_GPIO=y
CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=y
CONFIG_BOOT_SERIAL_DETECT_DELAY=30      # ms，去抖
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT=1000   # 台架配置，原 6000
```

体积代价 272 B（37,128 → 37,400 B）。`DETECT_DELAY=30` 是 `io_detect_pin()` 里读电平前的稳定时间，别写成 0。

### 2.2 台架窗口和出货入口是两套东西

这两个开关叠在一起，语义其实很别扭，必须说清楚：

| 配置 | 正常上电会发生什么 | 适用 |
|---|---|---|
| `WAIT_FOR_DFU=y, TIMEOUT=6000` | 每次都先监听 6 s，没人理才跳到应用 | 21 章当时的台架配置 |
| `WAIT_FOR_DFU=y, TIMEOUT=1000` | 每次都先监听 1 s（**本轮**） | 台架 + 自动复位脚本：`--reset` 灌包还来得及 |
| `WAIT_FOR_DFU=n` + `ENTRANCE_GPIO=y` | 只在按键按住时监听，否则直接跳应用，延迟 **0.256 s**（§2.5 实测） | **出货** |
| `WAIT_FOR_DFU=n` + `ENTRANCE_GPIO=n` | 永远进不去 recovery | 烤死了，别这么配 |

台架那一版停在第二行（TIMEOUT=1000），因为 OTA 客户端靠 pyocd 复位、然后立刻往串口发 `list`，窗口一撤就抢不进去（除非每次人手按 PA0）。**出货那一档后来补了实测**：不改客户端，改用"复位后 142 ms halt 抢读 MCUboot 自己的 `up[1]`"拿到 `[0:0:0.256]`，顺带用 `list -> None` 反证了"只能按键进"——过程在 §2.5，配置与命令速查集中在[第 24 章](24-今天这轮改了什么-双槽边界与命令速查.md) §2。

诚实边界还有一条：**按键那条路我没有物理按过**。能确认的只有“alias 被 `io.c` 解析成功”——依据是编译过了（否则 `#error`），以及 `.config` 里 `CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=y` 确实生效。真按下去能不能进，需要一只手。

### 2.3 证据不是秒表，是 MCUboot 自己的时间戳

我一开始想用串口收日志算时间，但 RTT 日志的时间戳本来就是 MCUboot 自己的 `k_uptime`，比自己掐表准。烧完 bootloader 后读 `up[1]`：

```text
# 改之前（WAIT_FOR_DFU_TIMEOUT=6000）
[00:00:00.000,000] <inf> mcuboot: Starting bootloader
[00:00:06.000,xxx] <inf> mcuboot: Bootloader chainload address offset: 0xc000
[00:00:06.000,xxx] <inf> mcuboot: Image version: v0.0.0
[00:00:06.000,xxx] <inf> mcuboot: Jumping to the first image slot

# 改之后（TIMEOUT=1000）
[00:00:00.000,000] <inf> mcuboot: Starting bootloader
[00:00:01.000,xxx] <inf> mcuboot: Bootloader chainload address offset: 0xc000
[00:00:01.000,xxx] <inf> mcuboot: Image version: v0.0.0
[00:00:01.000,xxx] <inf> mcuboot: Jumping to the first image slot
```

四条日志里，`Starting bootloader` 永远在 0.0，后面三条整体从 6.0 平移到 1.0——**平移量就是窗口砍掉的 5 s**，不是校验变快了（校验时间没变，它在窗口之后）。

### 2.4 副作用：窗口短了，客户端的超时要跟着短

这是本轮最容易被误判成“板子坏了”的坑。窗口从 6 s 压到 1 s 后，客户端原来那套参数直接失效：

```powershell
# 之前（窗口 6 s）
python tools\ota\smp_serial.py --port COM10 --timeout 3 --retry 3 list
# → 正常

# 窗口压到 1 s 后，同一条命令
python tools\ota\smp_serial.py --port COM10 --timeout 3 --retry 3 list
# → pre-check list -> None（每次都等满 3 s，跨过了整个 1 s 窗口）

# 改成
python tools\ota\smp_serial.py --port COM10 --timeout 0.6 --retry 8 list
# → 有回包
```

原因：`--timeout` 是**单次读的等待**，不是总预算。窗口 1 s、单次读等 3 s，等于第一次读就把窗口耗尽，然后复位重试也在窗口外。所以“窗口时长”这个常数会向上传染到客户端参数——**改了 bootloader 的 1024 ms，就得回头改客户端**。这条在 21 章没遇到，因为那时窗口 6 s 比客户端超时大得多，掩盖了这个问题。

### 2.5 出货配置实测：0.256 s（这轮把上一条的“推断”变成了数字）

上面那版“≈0”原本只是推断，因为一旦 `WAIT_FOR_DFU=n`，我那个“pyocd 复位 + 立刻抢窗口”的客户端就再也进不去了——**这恰恰就是出货语义**。但“进不去”本身给了一个干净的测量方法：

把 `sysbuild/mcuboot.conf` 改成

```conf
CONFIG_BOOT_SERIAL_ENTRANCE_GPIO=y
CONFIG_BOOT_SERIAL_DETECT_DELAY=30
CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=n      # 出货：不按键不进 recovery
#CONFIG_BOOT_SERIAL_WAIT_FOR_DFU=y
#CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT=1000
```

重编 MCUboot（40,952 → **40,832 B**，少了 120 B：`n` 之后那条 inactivity 超时路径整个被编掉了），只烧 bootloader（`.hex` 覆盖 `0x0..0xBFFF`，slot0 里的应用不动）。

**测量方法**：复位后**极短延时**就 halt，趁应用还没重写 RTT 控制块（它是同一块 0x20000500），抢读 MCUboot 自己的 `up[1]`。延时一点点往上加，看日志推进到哪一行：

```text
d=136ms  [0:0:0.0,0] <inf> mcuboot: Starting bootloader
d=140ms  [0:0:0.0,0] <inf> mcuboot: Starting bootloader          ← 还停在日志第一行
d=142ms  [0:0:0.0,0] <inf> mcuboot: Starting bootloader
         [0:0:0.256,0] <inf> mcuboot: Bootloader chainload address offset: 0xc000
         [0:0:0.257,0] <inf> mcuboot: Image version: v0.0.0
d=144ms  （同上，能稳定读到 0.256 / 0.257）
d=146ms  *** Booting Zephyr OS build 25851fa15cdc ***
         === f411_rtt ready: v4 (1.2.0, 呼吸灯+shell) ===       ← 应用已经接管 CB
```

（host 侧的 `d=` 比 MCUboot 的 uptime 小，是因为 `t.resume()` 本身要走几十毫秒；两个时钟不同源，别混着用。**以 MCUboot 自己的 `[0:0:0.256]` 为准**。）

结论：

| 配置 | MCUboot 跳到应用的时刻 | 比上一档省 |
|---|---|---|
| `WAIT_FOR_DFU=y, TIMEOUT=6000` | `[0:0:6.000]` | — |
| `WAIT_FOR_DFU=y, TIMEOUT=1000` | `[0:0:1.000]` | 5.0 s |
| **`WAIT_FOR_DFU=n` + GPIO** | **`[0:0:0.256]`** | **再省 0.744 s** |

那 256 ms 是什么：`Starting bootloader` 在 0.0，`chainload` 在 0.256，中间只有三件事——EC P-256 验签（75 KB 镜像的哈希 + 曲线运算）、serial recovery 初始化、RTT/console 起来。**这 256 ms 是签名带来的必要成本，不是浪费**：hash-only 时期这条线本来也在 0.2 s 量级，只是之前被 1 s 窗口盖住了看不见。想再往下砍就得关掉 `BOOT_ERASE_PROGRESSIVELY` / 减小日志，都属于拿安全性换。

反证也做了：这个配置下不复位按键，客户端连 `list` 都拿不到回包——

```text
python tools\ota\smp_serial.py --port COM10 --timeout 0.6 --retry 8 --raw list --reset
reset via pyocd ...
list -> None
```

**这个 `None` 就是“只能按键进 recovery”的证据**。台架要再做 OTA，把 `n` 改回 `y` + `1000` 重编重烧——这轮后面做双槽时就是这么来回切的（两次构建目录各留一份：`sysbuild4` = 出货 0.256 s，`sysbuild5` = 台架 1 s 窗口）。

---

## 3. raw 帧：27.0 s → 15.0 s

### 3.1 两种帧长什么样

MCUboot 的 serial recovery 默认跑 SMP-over-console，也就是“SMP 包套进 console 帧、整个 base64”：

```text
base64 模式（CONFIG_BOOT_SERIAL_RAW_PROTOCOL=n，默认）
  06 09 | b64( len(2B) | smp_payload | crc16(2B) )        ← 整帧 base64，边界靠 06 09 / 04 14 帧头
  04 14 | b64( ... )                                       ← 续帧

raw 模式（CONFIG_BOOT_SERIAL_RAW_PROTOCOL=y）
  8B SMP header | smp_payload                              ← 不 base64、不 CRC、不加 totlen
  边界靠 SMP 头里的 nh_len 自己算；乱帧靠 INPUT_TIMEOUT 重同步
```

开 raw 只要一行：

```conf
CONFIG_BOOT_SERIAL_RAW_PROTOCOL=y
CONFIG_BOOT_SERIAL_RAW_PROTOCOL_INPUT_TIMEOUT=y   # 默认 y，raw 下必须留
```

体积还小了 1,088 B（37,400 → 36,312 B），因为整个 base64 解码器和 CRC 都不用编进去。

客户端侧（`tools/ota/smp_serial.py`）加了 `build_raw()` / `parse_raw()` / `_read_raw()`，CLI 多一个 `--raw`：

```powershell
python tools\ota\smp_serial.py --port COM10 --timeout 0.6 --retry 8 --raw `
    upload --bin build\stm32f4\f411_rtt\sysbuild3\f411_rtt\zephyr\zephyr.signed.bin `
    --chunk 900 --reset
```

### 3.2 实测

同一块板、同一根 VCP、同一份固件：

| 协议 | chunk | 片数 | 墙钟 | 有效速率 |
|---|---|---|---|---|
| base64 | 512 | 147 | 27.0 s | 2.7 KB/s |
| **raw** | **900** | **84** | **15.0 s** | **5.0 KB/s** |
| raw（EC 签名镜像 75,183 B） | 900 | 84 | 15.4 s | 4.9 KB/s |

### 3.3 关键不在 base64，在“片数”

把两组数字除一下：`27.0 s / 147 片 = 184 ms`，`15.0 s / 84 片 = 179 ms`——**每片的固定成本几乎没变（约 180 ms）**，变的只是片数（147 → 84，1.75 倍），时间也就跟着降了 1.8 倍。

那 180 ms 花在哪？不是波特率。115200 8N1 的理论上限是 11.5 KB/s，而 raw 只跑到 5.0 KB/s；每片 900 B 在 115200 下只占 78 ms，剩下 100 ms 是**一次往返**（等 MCUboot 回复 06 09 的响应包）+ 边收边擦的 flash 写入。

所以结论要说得直白：**提速的杠杆是“每片更大”，不是“编码更省”**。raw 的价值是它去掉了 base64 的 4/3 税，让片能做大——base64 模式在 1024 B 帧上限下最多也就 700 出头，我当初取 512 是保守值，改成 ~700 大概能到 3.4 KB/s 左右。**这一点我没测**，但按上面的线性模型推得出来。写进教程是为了记住自己推的是哪一条。

### 3.4 坑：`--chunk 1000` 直接 `rc=3`

```text
python ... --raw upload --chunk 1000 ...
  chunk 0 -> rc=3     （第一片就废）
python ... --raw upload --chunk 900 ...
  chunk 0..83 -> rc=0
```

`CONFIG_BOOT_SERIAL_MAX_RECEIVE_SIZE=1024` 是**整个接收缓冲**，不是 payload 上限——里面还要装 8 字节 SMP 头 + CBOR 命令头。1000 + 头就溢出了，MCUboot 回一个 `rc=3`（`MG_ERR_INVAL`）。900 是安全线，别贴着 1024 去试。

### 3.5 raw 的代价：没有 CRC

base64 每帧带 CRC16，坏帧当场丢；raw 没有任何校验，坏一个字节只能等 `INPUT_TIMEOUT` 超时把缓冲清掉重同步。所以：

- **板载 VCP（DAP-Link 那根短线）**：raw 没问题，这轮 84 片全 `rc=0`；
- **长线 / 有干扰 / USB 转串口质量差**：raw 会把“帧坏了”变成“卡住 + 重试”，反而不如 base64 好诊断。

这条不是理论担忧——21 章那个 `rc=3` 的排查里，base64 的 CRC 至少能告诉你“是帧坏了还是命令坏了”，raw 只能告诉你“没回包”。

---

## 4. ECDSA P-256：让“签名”不再是半个

### 4.1 `NONE` 到底做了什么

`SB_CONFIG_BOOT_SIGNATURE_TYPE_NONE=y` 不是“不校验”，它是**只校验 hash**：镜像 TLV 里有一个 SHA256，boot 算一遍比一遍，对得上就跳。问题是——**镜像里没有密钥，也没有签名**，任何人拿 `imgtool` 造一张 hash 正确的镜像都能进。

用 `imgtool dumpinfo` 把两张镜像并排看，差别就一行：

| | hash-only（21 章的 `sysbuild2`） | ECDSA P-256（本轮 `sysbuild3`） |
|---|---|---|
| `img_size` | `0x12118`（74,008 B，同一份固件） | `0x12118`（同） |
| TLV area | `0x28`（40 B） | `0x97`（151 B） |
| TLV 类型 | `SHA256 (0x10)` | `SHA256 (0x10)` + `KEYHASH (0x1)` + **`ECDSASIG (0x22)`** |
| `imgtool verify -k root-ec-p256.pem` | **`No signature found for the given key`** | **`Image was correctly validated`** |
| `.signed.bin` | 75,072 B | 75,183 B（+111 B） |

511 字节的 TLV 差额（40 → 151）就是“KEYHASH + 64 字节 EC 签名”的全部成本。换算到镜像上只多 111 B，因为 hash-only 那张的 TLV 后面本来就有填充。

### 4.2 换真密钥的代价在 bootloader 上

```conf
# sysbuild.conf
SB_CONFIG_BOOTLOADER_MCUBOOT=y
SB_CONFIG_MCUBOOT_MODE_SINGLE_APP=y
SB_CONFIG_BOOT_SIGNATURE_TYPE_ECDSA_P256=y
# 密钥没显式配：默认取 $(ZEPHYR_MCUBOOT_MODULE_DIR)/root-ec-p256.pem
```

这个默认值是 `zephyr/share/sysbuild/images/bootloader/Kconfig` 里写死的 `BOOT_SIGNATURE_KEY_FILE`。所以**不用自己造密钥**也能先把链路跑通（下一节说这个默认值的危险性）。

体积账：

| 配置组合 | MCUboot 体积 | 占 48 KB |
|---|---|---|
| hash-only + base64（21 章初版） | 37,128 B | 75.5% |
| + GPIO 入口（本轮第一步） | 37,400 B | 76.1% |
| + raw 协议 | 36,312 B | 73.9% |
| **+ ECDSA P-256**（最终） | **40,952 B** | **83.3%** |

EC 验签比纯 hash 多约 3.5 KB —— mbedTLS 的 P-256 验签路径（+ 公钥解析）是实打实的代码。83.3% 还能塞，但**48 KB 这条线已经没有多少余量了**：再想加个 USB DFU 或者压缩，就得回到 21 章 §2 的分区重排。

### 4.3 板上的硬证据：旧镜像直接被拒

把 EC 签名的 bootloader 烧进去，slot0 里躺着的那张 **hash-only** 镜像（上一轮灌的）立刻失效：

```text
[00:00:01.000,xxx] <inf> mcuboot: Starting bootloader
[00:00:01.000,xxx] <err> mcuboot: Unable to find bootable image
```

然后灌入 EC 签名的那张（75,183 B，84 片全 `rc=0`，15.4 s），复位：

```text
[00:00:01.0] <inf> mcuboot: Bootloader chainload address offset: 0xc000
[00:00:01.0] <inf> mcuboot: Jumping to the first image slot
=== f411_rtt ready: v4 (1.2.0, 呼吸灯+shell) ===
[00:00:02.0] <inf> f411_rtt: [breath] duty= 778 us frame avg=1005 min=1002 max=1185 late=1
```

这两段日志放在一起，就是“签名真的生效”的完整证据链：**同一块 flash、同一份固件字节，只是换了 bootloader 里的公钥，旧的进不去、新的能进**。不需要额外解释。

### 4.4 换自己的密钥，以及默认密钥为什么不能出货

```powershell
# 1) 造一对 P-256 密钥（私钥自己留着，别进仓库）
python bootloader\mcuboot\scripts\imgtool.py keygen -k my-signing.pem -t ecdsa-p256

# 2) 让 sysbuild 用它签应用
SB_CONFIG_BOOT_SIGNATURE_KEY_FILE="C:/.../my-signing.pem"

# 3) 重烧 bootloader（公钥是编译进 boot 的）
```

必须记住的一条：**公钥在 bootloader 里，换密钥必须重烧 boot**。光改 `sysbuild.conf` 重编应用没用——新镜像会被旧 boot 的 KEYHASH 比对拒掉，表现和 4.3 里一模一样（`Unable to find bootable image`），很容易误判成“签名坏了”。

至于默认的 `root-ec-p256.pem`：它在 `bootloader/mcuboot/root-ec-p256.pem`，是 MCUboot 仓库里公开的 **demo 私钥**。用它能验证“签名链路通了”，但**等于没有安全**——谁都能拿这把私钥签一张镜像。出货前必须换。

### 4.5 一个没解释的边角

`sysbuild2` 那张 hash-only 镜像（75,072 B）往 **EC** bootloader 上传时，**第一片就 `rc=3`**（chunk 512 和 900 都试过）；而同一台板子、同一时刻、同一个客户端，传 `sysbuild3` 的签名镜像 84 片全 `rc=0`。

- 不是串口问题（同时刻另一张镜像能过）；
- 不是 chunk 问题（两种 chunk 都失败）；
- 不是窗口问题（`list` 都正常）。

最可能的解释是 MCUboot 在 upload 阶段就会看镜像头里的某些字段（长度/槽位/版本），但**我没查到具体在哪一处**，也不影响 4.3 的结论——真正该拒绝的地方是 boot 期，而它确实拒了。这个边角就记在这里，别当成“上传通道不稳定”去查错方向。

---

## 5. 双槽：只算账，不落地

### 5.1 先看扇区，别看容量

21 章按“16 KB 扇区”算过一版双槽，那是错的。STM32F411 512 KB 的扇区是不均匀的：

| 扇区 | 起始 | 大小 |
|---|---|---|
| 0–3 | `0x00000` | 16 KB × 4 |
| 4 | `0x10000` | 64 KB |
| 5–7 | `0x20000` | 128 KB × 3 |

也就是说 **16 KB 扇区只存在于前 64 KB**，`0x20000` 往后一个扇区就是 128 KB。分区边界必须落在扇区边界上，否则一次擦除会带走邻居——所以“slot 224 KB”这种算法在 `0x20000` 之后根本不成立。

### 5.2 真能落地的切法

| 段 | 起始 | 大小 | 占哪些扇区 |
|---|---|---|---|
| boot | `0x00000` | 48 KB | 0,1,2 |
| （空） | `0x0C000` | 80 KB | 3（16K）+ 4（64K） |
| slot0 | `0x20000` | 128 KB | 5 |
| slot1 | `0x40000` | 128 KB | 6 |
| scratch | `0x60000` | 128 KB | 7 |

合计 48 + 80 + 128 + 128 + 128 = 512 KB。

这个表里最刺眼的一行是：**每个槽从单槽模式的 464 KB 掉到 128 KB**。双槽的代价不是“再切 75 KB 出来”，而是扇区粒度把 336 KB 直接浪费掉——因为两个槽必须等大，而低地址的 80 KB 拼不进去（80 ≠ 128，拼成 208 又会把 slot1 顶到 256）。

75 KB 的镜像放进 128 KB 还剩 53 KB 余量（约 70%），能用，但**这就是“双槽”在这块板子上的真实价格**。要么接受，要么换片子。

### 5.3 为什么这轮不做

单槽 `SINGLE_APP` 是“直写 slot0 + 复位就跑”，双槽 `SWAP_USING_SCRATCH` 是另一套语义：

1. **升级路径**：从“写 slot0”变成“写 slot1 + 置 swap 标记 + 复位后搬移”；
2. **掉电恢复**：搬移过程中掉电，scratch 里的半份镜像要能续上或安全放弃——这是 MCUboot 的状态机，但**验收得注入**；
3. **flash 寿命**：swap 每次升级要额外擦写两个槽，scratch 128 KB 首当其冲。

至少三种失败注入（搬移前/搬移中/搬移后掉电）验完才敢说“双槽能用”。当前 75 KB 镜像在 464 KB 的槽里过得很舒服，**没有必须双槽的业务需求**（应用要能回滚到上一个版本，才值得付这笔空间）。所以这轮只在文档里把账算清楚，不动分区。

---

## 6. 还没做的（更新版）

| 项 | 状态 | 卡在哪 |
|---|---|---|
| 双槽 | ⏳ 已算账（§5），每槽 128 KB | 需要掉电注入验收，成本高于收益 |
| 按键进 recovery 的**物理**按压 | ⏳ 编译期已验证 alias，动作未做 | 需要一只手按住 PA0 再复位 |
| 出货配置 `WAIT_FOR_DFU=n`（≈0 延迟） | ✅ **实测 0.256 s**，且不按键时客户端 `list -> None` | 已烧 `sysbuild4`，见 §2.5 |
| `BOOT_ERASE_PROGRESSIVELY=n` 的提速 | ❌ 未试 | 会牺牲掉电安全，需要单独权衡 |
| 官方 mcumgr 客户端（`mcumgr-cli`） | ❌ 仍没接 | 本机 venv 里没有，自写客户端够用 |
| raw 模式的坏包注入 | ❌ 未做 | raw 没有 CRC，坏包场景只能用超时兜底，值得单独测一次 |
| RTT 的 shell 输入方向（`down` 通道语义） | ❌ 仍靠注入脚本 | 21 章遗留 |

---

## 7. 自己核对的命令

```powershell
# 0) 每次 west / 工具链前的环境（用户级变量里那个已删除的 module 会炸）
$env:EXTRA_ZEPHYR_MODULES="$PWD\kharon-boards;$PWD\elab-app-common"
$env:CMAKE_BUILD_PARALLEL_LEVEL="2"
$venv = "C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\python.exe"

# 1) 启动延迟：读 MCUboot 的时间戳，看后面三条是 1.0 还是 6.0
& $venv .work\read_banner.py

# 2) raw 链路还在不在
& $venv tools\ota\smp_serial.py --port COM10 --timeout 0.6 --retry 8 --raw list --reset

# 3) 镜像里到底有没有签名（TLV 三件套 + 用公钥验一遍）
& $venv bootloader\mcuboot\scripts\imgtool.py dumpinfo build\stm32f4\f411_rtt\sysbuild3\f411_rtt\zephyr\zephyr.signed.bin
& $venv bootloader\mcuboot\scripts\imgtool.py verify -k bootloader\mcuboot\root-ec-p256.pem build\stm32f4\f411_rtt\sysbuild3\f411_rtt\zephyr\zephyr.signed.bin
#   期望：type 里出现 ECDSASIG (0x22)；verify 输出 Image was correctly validated

# 4) 重做一次 OTA（约 15 s）
& $venv tools\ota\smp_serial.py --port COM10 --timeout 0.6 --retry 8 --raw `
    upload --bin build\stm32f4\f411_rtt\sysbuild3\f411_rtt\zephyr\zephyr.signed.bin --chunk 900 --reset
```

判据只有三条，缺一条都算没做成：

1. MCUboot 日志里 `chainload` 那三条的时间戳是 `1.0` 而不是 `6.0`；
2. `imgtool dumpinfo` 的 TLV 里有 `ECDSASIG (0x22)`，且 `verify` 通过；
3. 换 bootloader 后，**旧的 hash-only 镜像**报 `Unable to find bootable image`，新签名镜像能跳到 `0xc000` 并打出 `=== f411_rtt ready ===`。

---

## 8. 这一轮的一句话总结

21 章把“通路”搭起来了，这一章做的是**把通路上的三个常数从“能跑”调到“能出货”**：等 6 秒→等 1 秒（+ 按键入口）、每片 512→900（+ raw）、hash-only→ECDSA。三个都是配置，但每个都有一个副作用（客户端超时、chunk 头顶溢出、换密钥要重烧 boot），这三条副作用才是这一章真正值得记的东西。

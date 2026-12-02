# kharon_lcd 升级体系分析：16 MB Flash、MCUboot 与公网 OTA

- 对象：`applications/esp32s3/kharon_lcd`（ESP32-S3 **N16R8**：16 MB flash + 8 MB octal PSRAM）
- 分析日期：2026-11-24
- 起点：镜像直接链在 `0x0`，simple-boot，没有 bootloader；升级 = 拔 USB、整片重烧
- 现状：mcuboot 双槽（MOVE 模式）+ 局域网 `/ota` + 公网 HTTPS 拉取；云通道 v165 一次跑通，v169 换槽途中连打 5 次复位仍完成交换
- 状态：**链路已实机验收**；应用侧 60 s 自证窗口有已知的**常量同步缺陷**（见 2.8），不把它当"已完全闭环"
- ⚠️ 文中的版本号/槽内容会变，**判据、分区边界与 trailer 字节布局不变**

**证据口径**：`[源码]` 已逐行核对；`[构建产物]` 取自 `build/esp32s3/kharon_lcd/g4`；
`[实测]` 取自实机串口/HTTP 回执；`[推导]` 是按源码公式算出的值。

本文围绕三条线做分析，每条都落到可核对的代码、构建产物或实机数字：

1. **16 MB flash 怎么分**：每一段是谁、为什么是 6 MB 等大槽、槽尾 64 B trailer 是什么；
2. **Zephyr 里 MCUboot 怎么用**：sysbuild 编了什么、镜像怎么签名、MOVE 怎么换槽、pending/confirm 谁写；
3. **公网 OTA 的完整链路与加密手段**：NAT 后面的设备怎么升级、TLS/HMAC/签名/nonce/token 各挡什么。

---

## 0. 先看结论

三句话，后面每一节都在解释这三句：

```
flash 布局是“分区表说了算”，不是 ota.c 说了算；
换不换槽是“bootloader 说了算”，不是上传成功说了算；
公网 OTA 的安全是“四道锁各管一段”，不是“上了 TLS 就安全”。
```

对应到本项目的三条硬事实：

| 问题 | 结论 | 关键证据 |
|---|---|---|
| 16 MB 怎么分 | 两个 6 MB 等大槽 + 3.8 MB 数据区，槽尾 20 KB 是 trailer/交换区 | 板级 `partitions_kharon_16m.dtsi`；`zephyr.dts` 实际 `reg` |
| 换槽谁决定 | MCUboot 在重启时按 slot1 trailer 的 `swap_info` 决策；应用只负责"写 + 校验 + arm" | `swap_info=03`、`swap_type=PERM`；换槽后 `slot0.ver` 变、`swap` 回 1 |
| 公网凭什么可信 | TLS 挡链路、RSA 挡伪造固件、HMAC 挡伪造 OFFER、token+nonce 挡冒用/重放 | `cloudhub.py` 端点与门禁；`ota_req_check` 六道门；实机 v165 |

展开成一张关系图：

```
        ┌─────────────────────────────────────────────────────────┐
        │ 16 MB flash                                              │
        │  boot 64K │ sys 64K │ slot0 6M │ slot1 6M │ NVS │ assets │
        └─────────────────────────────────────────────────────────┘
                    ▲                        ▲
                    │ 启动时验签、选槽         │ OTA 只写这里（永不写运行槽）
                    │                        │
        ┌───────────┴──────────┐   ┌─────────┴──────────┐
        │ mcuboot（52,128 B）   │   │ app: ota.c / ota_cloud.c │
        │ MOVE + RSA-2048       │   │ 写槽 → 校验 → 打 pending │
        └──────────────────────┘   └────────────────────┘
                    ▲                        ▲
                    │                        │
        重启后由它决定“跑哪一槽”      公网：TLS + HMAC + nonce + token
```

**判据一句话：**

- 分区对不对，看 `zephyr.dts` 与 `FIXED_PARTITION_ID(slot0_partition)`，不看代码注释；
- 换槽成没成，看重启后的**镜像头版本**与 `mcuboot_swap_type()`，不看 `Loading image 0`；
- 公网 OTA 能不能信，看四件事是否同时成立：**证书固定、镜像签名、OFFER HMAC、nonce 递增**。

---

## 1. Flash 内存分布

### 1.1 真实分区表（16 MB）

来源：板级 `kharon-boards/boards/espressif/esp32s3_korvo/partitions_kharon_16m.dtsi`，
由板级 dts include；实际生效值可在 `build/.../kharon_lcd/zephyr/zephyr.dts` 核对。

| 分区 label | dts 节点 | 偏移 | 大小 | 结束 | 当前占用 |
|---|---|---|---|---|---|
| `mcuboot` | `partition@0` | `0x000000` | 64 KB | `0x00FFFF` | **52,128 B（79.5%）** |
| `sys` | `partition@10000` | `0x010000` | 64 KB | `0x01FFFF` | 预留，未挂文件系统 |
| `image-0` | `slot0_partition` | `0x020000` | **6144 KB** | `0x61FFFF` | v169，1,366,884 B（21.7%） |
| `image-1` | `slot1_partition` | `0x620000` | **6144 KB** | `0xC1FFFF` | v168（合法旧镜像） |
| `storage` | `partition@c20000` | `0xC20000` | 1024 KB | `0xD1FFFF` | NVS：Wi-Fi 凭据 / token / nonce / 断点 |
| `assets` | `partition@d20000` | `0xD20000` | 2880 KB | `0xFEFFFF` | 预留，当前为空 |
| `coredump` | `partition@ff0000` | `0xFF0000` | 64 KB | `0xFFFFFF` | 崩溃现场，本轮未落盘 |

合计：`64K + 64K + 6M + 6M + 1M + 2.8125M + 64K = 16 MB`，没有空洞。
槽起点固定在 `0x20000`，所有分区 64 KB 对齐。

> 这张表是**片内 16 MB NOR flash**（N16R8 的 `N`），不是 8 MB PSRAM（`R8`）。
> PSRAM 只做运行内存（LVGL 缓冲、网络缓冲），OTA 的写槽、校验、换槽都不碰它；
> 升级失败也不会"丢 PSRAM 里的东西"，因为重启后它本来就是空的。

> 这张表不是"设计稿"，是编译后真正烧进去的布局。判断依据：
> `zephyr.dts` 里的 `partition@...` 与 `reg = <offset size>`；不是文档抄来的数字。

### 1.2 为什么是"两个 6 MB 等大槽"

这不是拍脑袋，是三笔账算出来的：

1. **官方 16 MB 表不适合本板。** Zephyr 自带的 `partitions_0x0_amp_16M.dtsi` 给
   appcpu / lpcore 每个核都留了槽，单核的 Kharon 用不上；尾部还有 124 KB 空洞。
2. **MOVE 模式要求两个槽等大。** 它按扇区成对交换，slot0 与 slot1 必须一一对应；
   一大一小不是"浪费"，是直接不成立。
3. **数据区要留够。** 两槽 12 MB 之后还剩 4 MB：NVS 1 MB、assets 2.8125 MB、
   coredump 64 KB，正好铺满。assets 是给后续 UI 图片/字体预留的，现在空着但不能没有——
   等 UI 真要做的时候再改分区表，代价是又一次整片重烧 + 重新配网。

**账**：当前固件 1,366,884 B，占 6 MB 槽的 21.7%。看起来"很浪费"，
但双槽的意义不是装两个大固件，而是**运行槽和候选槽同时存在**：
升级时旧镜像必须原地保留，否则回滚无从谈起。想省空间只能砍功能或改差分升级，
不是把槽改小。

### 1.3 分区表怎么落地（这里有一个 sysbuild 的坑）

分区表写在板级 dtsi 里，再由板级 dts include：

```dts
/* partitions_kharon_16m.dtsi */
&flash0 {
        partitions {
                ranges;
                #address-cells = <1>;
                #size-cells = <1>;

                boot_partition: partition@0 {
                        compatible = "zephyr,mapped-partition";
                        reg = <0x0 DT_SIZE_K(64)>;
                        label = "mcuboot";
                };
                slot0_partition: partition@20000 {
                        compatible = "zephyr,mapped-partition";
                        reg = <0x20000 DT_SIZE_K(6144)>;
                        label = "image-0";
                };
                /* slot1 / storage / assets / coredump 同形，略 */
        };
};
```

**必须由板级 dts include，不能只放在 app 的 overlay 里。** 原因：

- sysbuild 下 mcuboot 是**独立的 CMake 工程**，app 目录的 `boards/*.overlay` 不会传给它；
- mcuboot 靠 `DT_NODELABEL(slot0_partition)` / `slot1_partition` 取烧写与交换地址；
- 只在 app overlay 里写，会出现"app 以为有双槽、bootloader 找不到槽"的分裂状态。

这也是为什么 `kharon-boards` 是独立模块：板级事实（flash 大小、分区、引脚）归板级，
app 只消费 `FIXED_PARTITION_ID(...)`。

### 1.4 槽尾不是数据区：trailer 的 64 B

mcuboot 在**每个槽的最后**留了一段 trailer，用来记"这次交换到哪一步、镜像是否确认"。
MOVE 模式还要为每个 4 KB 扇区记 12 B 的交换进度，所以实际预留比 64 B 大：

```
1536 个扇区 × 12 B = 18,432 B
+ RSA-2048 key 256 B
+ magic / swap info 32 B
≈ 18,720 B → 4 KB 对齐后占 20 KB
```

所以 6 MB 槽的**物理可用**是 `6,291,456 - 20,480 = 6,270,976 B`。
应用侧再留 44 KB 余量，`OTA_SLOT_MAX_BYTES = 6144 * 1024 - 64 * 1024 = 6,225,920 B`。
超过这个数**一个字节都不写**，直接 413——这是"物理溢出才算 FAIL"的硬门禁。

实测 slot0 的最后 64 B（`0x61FFC0–0x61FFFF`）：

```
FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF
64 DB 14 00 FF FF FF FF
03 FF FF FF FF FF FF FF
01 FF FF FF FF FF FF FF
01 FF FF FF FF FF FF FF
77 C2 95 F3 60 D2 EF 7F 35 52 50 0F 2C B6 79 80
```

逐字段对：

| 偏移（相对槽尾 64 B 起点） | 字节 | 含义 |
|---|---|---|
| `+0x00` | `FF ×16` | 未用的对齐区 |
| `+0x10` | `64 DB 14 00` | `swap_size = 0x0014DB64 = 1,366,884`，正是 v169 镜像大小 |
| `+0x18` | `03` + `FF ×7` | `swap_info`：image 0 + `BOOT_SWAP_TYPE_PERM(3)` |
| `+0x20` | `01` + `FF ×7` | `copy_done = BOOT_FLAG_SET(1)` |
| `+0x28` | `01` + `FF ×7` | `image_ok = BOOT_FLAG_SET(1)` |
| `+0x30` | 16 B | trailer magic，与源码常量逐字相同 |

magic 的出处：`bootloader/mcuboot/boot/bootutil/src/bootutil_public.c:60-68`，
`BOOT_MAX_ALIGN == 8` 时的常量就是这 16 字节。不是"随机数"，也不是"校验和"。

slot1 在没有 pending 时整段 `FF`（`0xC1FFC0–0xC1FFFF`）——
**"slot1 全是 FF"不是丢镜像，而是"没有待换槽状态"**。镜像本体在槽首，不在 trailer 里。

![16 MB 分区与槽尾 trailer](assets/upgrade-flash-map.svg)

### 1.5 三条核对命令

```powershell
# 1) 实际生效的分区（不是看 dtsi 源文件）
Select-String -LiteralPath `
  "$ws\build\esp32s3\kharon_lcd\g4\kharon_lcd\zephyr\zephyr.dts" `
  -Pattern "partition@|label = " | Select-Object -First 30

# 2) 两槽里到底是什么版本（设备在线时）
curl "http://10.115.126.238/api/ota/slots?k=s3portal123"

# 3) mcuboot 实际编进去的模式（不是看 sysbuild.conf 写了什么）
Select-String -LiteralPath `
  "$ws\build\esp32s3\kharon_lcd\g4\mcuboot\zephyr\.config" `
  -Pattern "BOOT_SWAP_USING|BOOT_SIGNATURE_TYPE|BOOT_DOWNGRADE"
```

`/api/ota/slots` 的返回里有两个关键字段：

```json
{
  "slot0": {"rc":0,"ver":"0.0.169","size":1366884,...},
  "slot1": {"rc":0,"ver":"0.0.168",...},
  "confirmed": true,
  "local_ver": 162,
  "swap": 1
}
```

- `swap: 1` = `BOOT_SWAP_TYPE_NONE`，**没有 pending**。不是"交换失败"；
- `swap: 3` = `BOOT_SWAP_TYPE_PERM`，有包待换槽；
- `confirmed: true` 来自 `boot_is_img_confirmed()`，它读的是运行槽 trailer 的 `image_ok`。

> 注意 `local_ver` 与 `slot0.ver` 在这个工程里是两个来源：
> `local_ver` 现在来自**运行槽镜像头**（`ota_running_version()`，启动时缓存），
> `gate_ver` 是 OTA 门禁实际使用的基准（`ota_gate_version()`），二者都随换槽变化；
> `slot0.ver` 是 `/api/ota/slots` 直接读到的槽内语义版本。
> 若运行镜像头读取失败，`gate_ver` 返回 `0xFFFFFFFF`，门禁失败关闭，不会退回编译期常量。
> 判断换槽是否成功，优先看 `local_ver` 与 `slot0.ver`。

---

## 2. Zephyr 里的 MCUboot 与 Zephyr 应用

### 2.1 sysbuild 到底多编了什么

普通 `west build` 只编一个应用。加了 `--sysbuild` 之后，一个构建目录里出现**两个独立的 CMake 工程**：

```
build/esp32s3/kharon_lcd/g4/
├── kharon_lcd/            ← app（你的 Zephyr 应用）
│   └── zephyr/
│       ├── zephyr.bin          1,366,548 B（未签名）
│       └── zephyr.signed.bin   1,366,884 B（实际烧录/OTA 的包）
├── mcuboot/               ← bootloader（独立工程）
│   └── zephyr/
│       └── zephyr.bin          52,128 B
└── _sysbuild/             ← 顶层编排、合并烧录参数
```

两个工程各自有 `.config`、各自的 `CMakeCache.txt`、各自的编译选项。
app 的 `prj.conf` 不会自动变成 mcuboot 的配置，反之亦然。
`SB_CONFIG_*` 是**顶层 sysbuild 的开关**，`CONFIG_*` 是**单个镜像内部的开关**。
把这两类写混，是 sysbuild 下最常见的"看起来配了、实际没生效"。

`sysbuild.conf` 在本工程只有三行（加注释）：

```conf
SB_CONFIG_BOOTLOADER_MCUBOOT=y
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET=n
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_MOVE=y
```

第一行：把 mcuboot 作为子镜像编进来。
后两行：**显式关掉 OFFSET、打开 MOVE**。为什么必须显式写？见 2.4。

### 2.2 三份配置的发言权：谁说话、谁只是申请

| 文件 | 作用域 | 它说的话算不算数 |
|---|---|---|
| `sysbuild.conf`（`SB_CONFIG_*`） | 顶层，决定"编不编 bootloader、用哪种模式" | **算**，会写进 mcuboot 的 `.config.sysbuild`，再强制进 `.config` |
| `prj.conf`（`CONFIG_*`） | app 镜像内部：flash 驱动、img manager、TLS、PSA | 只影响 app；`CONFIG_BOOTLOADER_MCUBOOT=y` 只是让 app 认识这套 API，**不等于编了 bootloader** |
| `mcuboot.conf`（若放在 app 目录） | 看起来像 mcuboot 配置 | **在 sysbuild 下整份不生效**（除非把 mcuboot 当主工程编） |

早期 4 MB 的 `s3_wifi_portal` 已经踩过一次：`mcuboot.conf` 里写 `CONFIG_BOOT_SWAP_USING_MOVE=y`，
编出来的却是 `OFFSET=y / MOVE=n`。根因是 sysbuild 的 Kconfig 默认值
（`zephyr/share/sysbuild/images/bootloader/Kconfig` 的 `choice MCUBOOT_MODE` 默认
`MCUBOOT_MODE_SWAP_USING_OFFSET`），而 `mcuboot.conf` 根本没进 mcuboot 子工程的
`CONF_FILE`。**三者不一致时，以 `mcuboot/zephyr/.config` 为准。**

本工程的实际值（`g4/mcuboot/zephyr/.config`）：

```conf
CONFIG_BOOT_SIGNATURE_TYPE_RSA=y
CONFIG_BOOT_SIGNATURE_TYPE_RSA_LEN=2048
# CONFIG_BOOT_SWAP_USING_SCRATCH is not set
# CONFIG_BOOT_SWAP_USING_OFFSET is not set
CONFIG_BOOT_SWAP_USING_MOVE=y
# CONFIG_BOOT_UPGRADE_ONLY is not set
CONFIG_MCUBOOT_LOG_LEVEL_OFF=y
```

`CONFIG_MCUBOOT_LOG_LEVEL_OFF=y` 是有意的：64 KB 的 boot 分区只剩约 13 KB 余量，
开 INFO 日志会挤掉功能。代价是**看不到 mcuboot 自己的 swap 决策日志**；
串口里那行 `Loading image 0 - slot 0` 是 ESP-IDF 端口打的，不是 mcuboot 的 swap 日志
（见 2.10）。

### 2.3 镜像怎么被签名：+336 B 是从哪来的

sysbuild 在 app 编完之后自动调 imgtool（`build.ninja` 里能抓到完整命令）：

```powershell
python bootloader/mcuboot/scripts/imgtool.py sign `
  --version 0.0.0+0 `
  --header-size 0x20 `
  --slot-size 6291456 `
  --align 4 `
  --key bootloader/mcuboot/root-rsa-2048.pem `
  zephyr.bin zephyr.signed.bin
```

实测体积：

| 文件 | 大小 | 差值 |
|---|---|---|
| `zephyr.bin` | 1,366,548 B | — |
| `zephyr.signed.bin` | 1,366,884 B | **+336 B** |
| 其中镜像头 | 32 B（`--header-size 0x20`） | |
| 其中 TLV 合计 | 304 B（签名 256 + key hash 32 + 两个 TLV 头 8×2） | |

镜像头的关键字段（`api_dev.c` 里的解析与之一致）：

```
+0   magic(u32)      = 0x96f3b83d
+4   load_addr(u32)
+8   hdr_size(u16) / pad(u16)
+12  img_size(u32)
+16  flags(u32)
+20  ver.major(u8) / ver.minor(u8) / ver.revision(u16)
+24  build_num(u32)
```

**自动签名用的是 `0.0.0+0`，这是 sysbuild 的默认值，不是你的发版号。**
真正发布前必须用显式版本重签一次，否则：

- 镜像头版本是 0.0.0；
- 设备版本门禁会认为"没有更新"（`0 <= local_ver`），直接 409；
- 云发布脚本 `ota_offer.py` 读版本也会失败。

发版重签（本项目 v169 的实际命令，只改了版本与输出名）：

```powershell
python bootloader/mcuboot/scripts/imgtool.py sign `
  --version 0.0.169 `
  --header-size 0x20 `
  --slot-size 6291456 `
  --align 4 `
  --key bootloader/mcuboot/root-rsa-2048.pem `
  zephyr.bin .work/kharon_v169.signed.bin
```

重签后读头验证：

```
magic=0x96f3b83d  ver=0.0.169  file=1,366,884 B
```

**镜像头版本与 `OTA_LOCAL_VERSION` 仍是两套数，发版时必须手工对齐；但门禁已经不再依赖常量。**

当前实现：

- `ota_req_check` 的基准改成 `ota_gate_version()`，来自启动时缓存的运行槽镜像头
  （`boot_read_bank_header()`，只在系统线程读一次，不放进 MQTT/TLS 回调线程）；
- 自证窗口的 `cand_ver == ...` 也改成比较 `ota_running_version()`；
- 运行镜像头读不到时 `gate_ver = 0xFFFFFFFF`，门禁失败关闭，不会退回编译期常量误放旧包；
- 发版脚本（`tools/ota_push.py` 的 `resigned()`）仍应校验签名输出头版本等于
  `OTA_LOCAL_VERSION`；这是发布流程的第二道保险，不是门禁的替代。

私钥 `root-rsa-2048.pem` 只在发布机；bootloader 侧只有公钥
（构建时 `imgtool getpub` 生成 `autogen-pubkey.c`）。**设备永远不需要私钥。**

### 2.4 换槽模式：五种模式，为什么本板必须是 MOVE

`zephyr/share/sysbuild/images/bootloader/Kconfig` 提供的模式：

| 模式 | 需要 scratch？ | 掉电可续？ | 旧镜像还能回滚？ | 本板 |
|---|---|---|---|---|
| `SWAP_USING_SCRATCH` | 要第三块 scratch 分区 | 是 | 是 | ❌ 分区表没有 scratch |
| `SWAP_USING_OFFSET` | 不要 | 是（有状态区） | **否**（旧镜像落在 `+0`，不被认作合法升级镜像） | ❌ 早期 portal 实测 |
| `SWAP_USING_MOVE` | 不要 | 是（逐扇区状态） | **是**（新旧都在槽首） | ✅ 本板 |
| `OVERWRITE_ONLY` | 不要 | 差 | 否（旧镜像被覆盖） | ❌ |
| `DIRECT_XIP` | 不要 | — | 有限（按版本挑槽） | ❌ 早期 portal 评估 |

两个关键结论：

1. **OFFSET 不是"另一种 MOVE"**。OFFSET 让镜像从槽首 `+0x1000` 开始写，swap 完成后
   旧镜像被放回 `slot1 +0`；这个布局**不是合法的升级镜像**，想"把旧槽打 pending 回滚"
   会被 bootloader 判无效并整槽擦除。早期 portal 的实测就是这么翻车的。
2. **MOVE 的代价是"两槽必须等大"**。它按扇区成对搬，没有第三块区域；
   好处是 swap 前后镜像都在槽首，slot1 里那份旧镜像**始终是合法可读的升级包**，
   应用层才能"再打一次 pending"实现回退。

本板的 `sysbuild.conf` 因此显式写：

```conf
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET=n
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_MOVE=y
```

不写行不行？不行。默认是 OFFSET，而 OFFSET 在 16 MB 双槽上能编、能跑、能升级，
**只是回滚会静默失效**——这类"默认值坑"只有真去测回退才会暴露。

### 2.5 一次升级的状态机：pending / confirmed / permanent

![MOVE 换槽的五段生命周期](assets/upgrade-mcuboot-swap.svg)

| 阶段 | 谁做的 | flash 上的证据 | 应用能看到的 |
|---|---|---|---|
| ① 运行 v169 | bootloader 选 slot0 | slot0 trailer：`swap_info=03 / copy_done=1 / image_ok=1` | `slot0.ver=0.0.169`、`swap=1` |
| ② 上传 v170 | app `ota.c` / `ota_cloud.c` | slot1 写入候选镜像（约 1.37 MB）；**trailer 还没动** | 上传 200，但 `swap` 仍 1 |
| ③ 打 pending | app `boot_request_upgrade(BOOT_UPGRADE_PERMANENT)` | slot1 trailer：`swap_info=03`（PERM） | `mcuboot_swap_type()==3` |
| ④ 重启交换 | mcuboot，MOVE 逐扇区 | slot0 `swap_size=0x14DB64`；两边 trailer 状态推进 | 重启后 `slot0.ver` 变 0.0.170 |
| ⑤ 自证 | app 60 s 窗口 | 通过：清 marker；失败：再对 slot1 打 pending | `cand`、`crash`、`win` 字段 |

**关键认知：`boot_request_upgrade()` 只是在 trailer 里写一个"下次请换槽"的标记，
它不搬任何字节。** 真正搬是下次上电时 mcuboot 做的。所以"上传成功"和"升级成功"
之间隔着一次重启，且这次重启由 bootloader 主导。

`BOOT_UPGRADE_PERMANENT` 对应 `BOOT_SWAP_TYPE_PERM(3)`：
换过去就永久留下，不进入"试跑待确认"状态。为什么不选 `BOOT_UPGRADE_TEST`？
见 2.7，这是 ESP32 的硬限制，不是偏好。

### 2.6 trailer 字节逐字段（再细一层）

`struct image_trailer`（`bootutil.h:68-79`）在 `BOOT_MAX_ALIGN=8` 时是：

```
swap_type(1) + pad(7)
copy_done(1) + pad(7)
image_ok(1) + pad(7)
magic(16)
```

再加上 `boot_swap_info_off` 之前 8 B 的 `swap_size`，就得到实测那 48 B。
`BOOT_FLAG_SET = 1`、`BOOT_FLAG_UNSET = 3`（源码注释明确要求 1 不能改，
因为它会原样写进 flash）。

`swap_info` 一个字节同时装两个信息：

```
bit7..4 = image_num（本板只有 image 0）
bit3..0 = swap_type（1=NONE / 2=TEST / 3=PERM / 4=REVERT / 5=FAIL）
```

所以 slot0 的 `03` 读作"image 0，PERM 已完成"。
slot1 全 `FF` 读作"没有 swap_info，即没有待处理状态"。

**为什么 `copy_done` 和 `image_ok` 都要有？**
MOVE 交换分两半：先把候选搬到主槽（copy），再把主槽旧镜像搬回候选槽（swap back）。
`copy_done` 标记前半完成，`image_ok` 标记"这版被确认了"。掉电落在任何一步，
bootloader 都能根据这两个位决定"继续、重来还是回退"。

### 2.7 为什么不能用 TEST：ESP32 XIP 的硬限制

`BOOT_UPGRADE_TEST` 的语义是"先试跑，应用起来后调 `boot_write_img_confirmed()`
把 `image_ok` 写进**当前运行槽**的 trailer；不确认就下次回滚"。

在 ESP32-S3 上这条走不通：

- app 是 XIP，直接在 slot0 里执行；
- 往 slot0 自己的 trailer 写 `image_ok`，实测 `boot_write_img_confirmed()` 稳定返回 **-5**；
- 结果：TEST 镜像**永远转不了正**，每次重启都回滚，等于刷了个一次性的固件。

所以本工程只能 `PERMANENT`：

```c
/* src/l0/ota.c:1038 */
rc = boot_request_upgrade(BOOT_UPGRADE_PERMANENT);
```

代价必须说清：**mcuboot 层面没有"新固件崩了自动回退"**。回退能力靠应用层补，见 2.8。

> 这不是"设计得不好"，是"XIP + 运行槽 trailer 不可写"的物理约束。
> 换到 RAM-load 或 DIRECT_XIP 的芯片，TEST 才有意义。

### 2.8 应用侧的 60 s 自证窗口：PERMANENT 之上的补丁

`ota.c` 在打 pending 的同时记两个 NVS 键：

```c
settings_save_one("s3ota/hv", &cand_ver,  4);   /* 候选版本 */
settings_save_one("s3ota/hc", &cand_crash,4);   /* 打 pending 时的崩溃计数 */
```

重启后新固件在 `ota_confirm_if_healthy(link_ok)` 里检查四件事：

| 检查 | 判据 | 不通过的动作 |
|---|---|---|
| 跑的是不是候选版本 | `ota_running_version() == cand_ver` | 丢弃 marker（判定"不是候选/已回退"；运行镜像头不可读时回退常量，可能误判） |
| 崩溃计数有没有涨 | `ops_boot_crash_count() <= cand_crash` | 再对 slot1 打 pending，重启回退 |
| 上次是不是干净退出 | `ops_boot_last_clean()` + `rst in {poweron,brownout,pwr_glitch}` | 判为窗口内掉电，回退 |
| 链路是否持续正常 | 60 s 内 `link_ok` 一直真 | 判为"新固件起不来业务"，回退 |

`OTA_SELFTEST_MS = 60 * 1000`。窗口从主循环周期检查开始算（10 s 一个 tick），不是从"升级完成"算。

**这个失效条件已经修掉：** 第一判据现在比的是
`ota_running_version()`（启动时缓存的运行槽镜像头）与 `cand_ver`（OFFER 版本），
不再比编译期常量。若镜像头读取失败，`ota_running_version()` 回退常量仅用于显示，
门禁侧则用 `ota_gate_version() = 0xFFFFFFFF` 失败关闭。

**边界（不要吹成"防砖"）：**

- 候选固件要是连 `main()` 都跑不到，窗口代码没机会执行，只能 USB 重刷；
- 回退动作是"对 slot1 再打一次 pending"，依赖 MOVE 让 slot1 里的旧镜像仍然合法；
- `OTA_SELFTEST_FORCE_FAIL` 是故障注入开关，默认 0，用来在台面上验证回退路径。

一句话：**mcuboot 保证"换过去"，应用层设计用来保证"换错了能换回来"——但前提是常量与候选版本对齐；对不齐时窗口会空转，只剩 PERMANENT。**

### 2.9 掉电打断实测：5 次复位仍完成交换

MOVE 的价值要在"换到一半断电"时看。做法：

1. 局域网推 v169 到 slot1，`swap=3`；
2. 触发重启，在 **0.55 / 0.80 / 1.05 / 1.30 / 1.55 s** 连打 5 次硬复位
   （USB-CDC 的 RTS 脉冲；是芯片复位，不是真拔电）；
3. 放行，读结果。

结果：

```
slot0 = 0.0.169
slot1 = 0.0.168
confirmed = true
swap = 1 (NONE)
trailer slot0 = ... 03 | 01 | 01 | 77 C2 95 F3 ...
crash 计数不涨
```

解读：

- 复位点分布在 0.55–1.55 s，意图覆盖"重启后 mcuboot 刚开始搬"的早期窗口，最终镜像**完整且有效**；
- trailer 的 `copy_done=1 / image_ok=1 / magic` 齐全，没有"半截状态"；
- `crash` 不涨，因为硬复位不算异常崩溃，`ops.c` 只记 panic/WDT/brownout 等。

**限制也要写清**：这是"复位打断"，不是"真拔电"；USB 复位走的是芯片复位路径，
flash 写入时序与真掉电不完全等价。真掉电测试需要可编程电源，本轮没做。

### 2.10 四个常见误判

| 现象 | 错误结论 | 正确读法 |
|---|---|---|
| 串口 `Loading image 0 - slot 0` | "没换槽" | slot0 是**物理主槽**；换槽后新镜像就在 slot0。要看镜像头版本 |
| `/api/ota/slots` 里 `swap: 1` | "交换失败" | `1 = BOOT_SWAP_TYPE_NONE`，表示没有 pending；`3` 才是有包待换 |
| `confirmed: false` | "新固件没被确认/升级失败" | 它读**运行槽 trailer 的 `image_ok`**；首次启动、或运行槽从未被 bootloader 置位时就是 false。判成败看 `slot0.ver` 与 `swap`，不看这个字段 |
| `slot1` trailer 全 `FF` | "slot1 空了/镜像丢了" | trailer 只在 pending 时写；镜像本体在槽首，`/api/ota/slots` 能读到 `ver=0.0.168` |

---

## 3. 公网 OTA 的完整链路

### 3.1 为什么是 pull，不是 push

设备在 NAT/防火墙后面，公网不可直达。可行方案只有两种：

- **push**：VPS 主动连设备 —— 需要端口映射/内网穿透，设备要监听公网，攻击面大；
- **pull**：设备主动连 VPS 问"有没有我的包" —— 只需出站 8443，设备零监听。

本工程选 pull：

```
设备（NAT 后） ──出站 TLS 8443──> VPS cloudhub ──> /opt/hub/fw/*.signed.bin
       ▲                                  │
       └──────── OFFER（JSON） ───────────┘
```

VPS **只负责鉴权、排队、发号与搬运**：它没有 PSK，算不出 OFFER 的 HMAC；
它也不持有签名私钥，换不了固件。真正的"这个包能不能装"由设备端独立判。

### 3.2 云端端点表

实现：VPS `/opt/hub/cloudhub.py`（`ThreadingHTTPServer` + `SSLContext(PROTOCOL_TLS_SERVER)`，
`minimum_version = TLSv1_2`）。

| 方法 | 路径 | 鉴权 | 行为 |
|---|---|---|---|
| GET | `/v1/health` | 无 | 探活 |
| GET | `/v1/ota/check?dev=X` | `X-Dev-Token` | 无 OFFER → **204**；有 → **200 + OFFER JSON** |
| POST | `/v1/ota/offer` | `X-Admin-Token` | 排 OFFER（`offers` 表 upsert） |
| POST | `/v1/ota/clear?dev=X` | `X-Admin-Token` | 撤 OFFER |
| GET | `/v1/ota/status?dev=X` | `X-Admin-Token` | 查设备最近一次 report |
| POST | `/v1/ota/report?dev=X` | `X-Dev-Token` | 设备回传结果 |
| POST | `/v1/nonce/next?dev=X` | `X-Admin-Token` | VPS 单调计数器发 nonce |
| GET | `/fw/<file>?dev=X` | `X-Dev-Token` | 固件下载，支持 `Range` |

两个 token 用 `hmac.compare_digest` 比，不存明文日志；设备 token 在 sqlite `devices` 表，
admin token 在 `/opt/hub/data/admin_token`（权限 600）。

### 3.3 设备端状态机

`ota_cloud.c` 的状态只有六个名字（`st_name()`）：

```
idle → check → gate → dl → verify → report → idle
```

对应代码路径：

| 状态 | 代码 | 干什么 | 失败后 |
|---|---|---|---|
| `check` | `cloud_run_once_body` 第一步 | TLS 连接 + `GET /v1/ota/check` | 退避 1→2→5→10→15 min |
| `gate` | `offer_sanity` + `offer_gate` | dev/proto/sha/ver/size/nonce/HMAC 全过 | 上报 `fail`，不下载 |
| `dl` | `cloud_download` | `GET /fw/...`，流式写 slot1 | 保留段锚点，下次续传 |
| `verify` | `ota_sess_finish` | 整包 sha256 + flash 回读 + 镜像格式 | 不切槽，上报 `fail` |
| `report` | `hub_report` | 上报 `{ver,result,note}` | 只影响可见性，不影响已装好的包 |
| `idle` | `cloud_run_once` 收尾 | 无论从哪条 early return 出来都归零 | — |

**这里有一个修复过的真坑**：早期 `check` 收到 204 就直接 `return`，`st` 停在 `check`，
`ota_cloud_busy()` 永远为真；现场表现是 `portal ocheck` 一直 `busy=1`，
VPS 访问日志里再也看不到 check。修法是把收尾收敛到 `cloud_run_once()` 外层，
不管 body 从哪条路径退出都归 `idle`（`ota_cloud.c:855-868`）。

### 3.4 OFFER 的六个门禁

OFFER 是一个 JSON（`ota_offer.py` 生成）：

```json
{
  "proto": 3,
  "dev": "s3-0001",
  "ver": 169,
  "file": "fw-169.signed.bin",
  "size": 1366884,
  "sha256": "…64 hex…",
  "nonce": 1795010370,
  "force": 0,
  "auth": "…HMAC 64 hex…",
  "reboot": 1
}
```

设备端先用 `offer_sanity` 做形状/归属预检，再把 OFFER 字段翻成局域网协议同款伪头，走
`ota_req_check` 的六道门（下面顺序与 `ota_engine.c:162-245` 逐条一致）：

1. **必填头**：`Content-Length / X-Version / X-Nonce` 有一个为 0 就 `NO_HDR`。
2. **期望摘要**：`X-Sha256` 必须正好 64 个十六进制字符，否则 `NO_SHA`——没有它，
   设备只能证明"写进 flash 的字节和收到的一致"，证明不了"这就是被批准的那一版"。
3. **HMAC**：用 `HMAC-SHA256(PSK, "ver|size|sha256|nonce|force")`，常数时间比对，
   失败 `AUTH`。**放在体积/版本之前**：未授权方连"包有多大"都问不出来。
4. **体积**：`size <= OTA_SLOT_MAX_BYTES`（6,225,920 B），否则 `TOO_BIG`（413）。
5. **nonce 递增**：`nonce > g_nonce_last`，否则 `REPLAY`（403）。`force` 越不过这一条。
6. **版本更新**：`ver > ota_gate_version()`，否则 `OLD_VER`（409）。
   `ota_gate_version()` 来自运行槽镜像头（启动时缓存），不是编译期 `OTA_LOCAL_VERSION`；
   镜像头不可读时返回 `0xFFFFFFFF`，门禁失败关闭。`force=1` 可越过这一条
   （**连降级也放行**），但越不过 size / nonce / 完整性——它是运维口，不是安全默认。

`offer_sanity` 额外拦：`proto != 3`、`dev` 不是本机、`file/sha256/auth` 为空、
`sha256` 长度不是 64、`ver/size/nonce <= 0`。它**不做第二份鉴权/版本判断**，
避免两条通道口径分叉；真正的门禁只有 `ota_req_check` 这一把尺。

**公网通道刻意不提供 `X-Key` 弱口令档**：局域网页面可以用共享口令（浏览器算不了 HMAC），
公网必须是 HMAC。这是"同一套门禁、不同强度"的明确取舍。

### 3.5 下载：Range、256 KB 段锚点、双摘要

![公网 OTA 的端到端时序](assets/upgrade-cloud-ota.svg)

下载请求（`cloud_download`）：

```http
GET /fw/fw-169.signed.bin?dev=s3-0001 HTTP/1.1
Host: 120.76.230.17:8443
X-Dev-Token: <48 B，不进日志>
Range: bytes=1048576-          ← 有断点时才有
Connection: close
```

云端支持 `Range`，返回 **206 + Content-Range**；如果设备带 Range 却收到 200，
说明云端不在断点态（记录 stale），设备会作废断点、全量重下一次，不死循环。

设备侧断点规则：

- 段大小 `OTA_RESUME_SEG = 256 KB`；
- 只落**段边界**，记录在 NVS `s3ota/rb`：
  magic / 总长 / 版本 / 期望摘要 / 已确认偏移 / 已完成段摘要；
- 加载时做 stale 校验，不符就丢弃走全量；
- `be_begin` 返回正数表示续传偏移，引擎只收剩下的 `total - off`；
- 续传成功必须同时把 `stream.bytes_written` 和 `stream.erased_up_to` 设成 `off`
  （后者归零会重擦已写好的开头）。

收满后**两次比对，缺一不可**：

1. **期望摘要**：`expected-sha256`（OFFER 里的）对上 —— 拦"包被换掉"；
2. **回读校验**：`flash_img_check` + 回读已写区间重算 —— 拦"根本没写进去"。

```
expected-sha256 MATCH
whole-sha256 MATCH (1366884 bytes)
```

### 3.6 装槽、重启、回执

校验通过后：

```c
ota_arm_upgrade(off->ver, req->nonce);
  → boot_request_upgrade(BOOT_UPGRADE_PERMANENT)
  → ota_nonce_bump(nonce)        /* nonce 落 NVS，防重放 */
  → 清断点记录
  → ota_arm_candidate(ver, crash)
```

然后 `hub_report`：

```json
{"ver":169,"result":"ok","note":""}
```

**先 report 再 reboot**：否则 VPS 上永远看不到这次结果，只能靠下次 check 猜。
设备当前实现是"装好即冷重启"；`ota_offer.py --reboot` 只是把 `reboot` 字段写进 JSON，
设备端的 `offer_descr` 并没有解析它——**真正行为由 `ota_cloud.c` 收尾决定**。
这是发布端与设备端的一处轻微协议漂移，见第 6 节。

### 3.7 实测数字

云通道（v165，首次真正跑通）：

| 阶段 | 实测 |
|---|---|
| OFFER | `ver=165 size=1,366,884`，nonce 由 VPS 发号 |
| 下载 | `total=68,743 ms`，**19 KB/s**，`resumed=0` |
| 校验 | expected + whole sha256 双 MATCH |
| 装槽 | `arm_upgrade: slot1 pending, ver=165 nonce=1795010370 (PERMANENT)` |
| 重启 | 设备装槽成功后**无条件冷重启**（`reboot` 字段未被解析） |
| 结果 | `slot0=0.0.165 / slot1=0.0.0 / confirmed=true / swap=1` |

> 为什么 `slot1=0.0.0` 不等于"slot1 空了"：它是换槽前的旧镜像，只是那个旧镜像本身
> 就是自动签名的 `0.0.0` 头（`size=1366260`、magic 仍在）。MOVE 把旧镜像留在了槽首，
> 所以它仍然是一个合法可读的升级包——这正是能"再打 pending 回滚"的前提。

局域网通道（v164，同一块板、同一 WiFi）：

| 阶段 | 实测 |
|---|---|
| 上传 | 1,366,628 B，**31.0 s**，约 **43 KB/s** |
| 校验 | 200 `{"ok":true,"reboot":false}` |

**为什么公网耗时是局域网的两倍多？** 不是 TLS 算力不够，是公网 RTT + VPS 带宽 + 单连接阻塞式收发。
19 KB/s 对 1.37 MB 可接受；真要做到 100 KB/s 级，需要多连接/更大窗口，
属于传输优化，不是协议问题。

### 3.8 失败分类

| 现象 | 最可能的原因 | 查哪里 |
|---|---|---|
| `check` 永远 204 | 没有 OFFER / OFFER 被 clear / dev 不匹配 | VPS `offers` 表；`ota_offer.py` 的 `--dev` |
| `check` 401 | token 没进 NVS / 写错 | `portal ostat` 的 `token`；VPS `devices` 表 |
| `check` 一直没请求 | `if (!g_token_ok) continue;` 静默跳过 | 这是**没有日志**的门；先看 `ostat` |
| `gate` 失败 | HMAC 串不一致 / nonce 旧 / 版本没升 | 设备日志的 `why`；两端 canonical 逐字比 |
| 下载 401 | token 缺失/写错，或文件不在 `/opt/hub/fw` | `portal ostat`；VPS 固件目录 |
| 下载 200 但内容不对 | 云端文件被换 / scp 没传完 | 比 `size` 与 `sha256` |
| `verify failed: sha mismatch` | 包坏了 / 期望摘要与文件不一致 | 重签重传，别改代码绕 |
| `arm_upgrade failed` | trailer 写失败 / 槽已满 | 槽容量、flash 健康、`swap` 状态 |

---

## 4. 加密手段：四道锁，各挡什么

![四道锁的分工](assets/upgrade-security-layers.svg)

### 4.1 总览

| 层 | 机制 | 保护对象 | 失败表现 |
|---|---|---|---|
| 传输 | TLS 1.2 + CA 固定 + IP SAN | 链路上的 OFFER 与固件字节 | 中间人换证书 → 握手失败 |
| 镜像 | RSA-2048 签名（TLV） | "这个包能不能启动" | bootloader 验签失败，不启动/不交换 |
| 请求 | HMAC-SHA256(PSK, 规范串) | "这条升级命令是不是我发的" | 401 noauth / badauth |
| 会话 | token + nonce | "你是谁、这条命令是不是旧的" | 401 badtoken / 403 replay |

**它们不能互相替代**：

- TLS 只保证"你连的是 120.76.230.17，且这条线没人偷看"；VPS 自己作恶它挡不住；
- 签名只保证"包是私钥持有者做的"；它不保证"这次升级请求合法"；
- HMAC 只保证"请求字段没被改"；它不加密固件内容，也不防重放；
- nonce 只保证"旧 OFFER 不能再用"；它不证明设备身份。

**明确没做的（别把"签名"当"加密"）：** 本工程没有开镜像加密（`imgtool encrypt` /
MCUboot `BOOT_ENCRYPTION`），也没有开 ESP32 flash encryption。传输靠 TLS，
落到 flash 的镜像仍是明文；RSA-2048 签名只证明"来源 + 完整"，不提供保密性。
要防"拆 flash 直接读固件/改固件"，需要 flash encryption + secure boot v2，
这是另一条产线级工作，见第 7 节。

### 4.2 TLS：证书固定到底固定了什么

设备侧（`ota_cloud.c:hub_connect`）：

```c
int fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TLS_1_2);
int tag = HUB_SEC_TAG;                        /* 1 */
zsock_setsockopt(fd, SOL_TLS, TLS_SEC_TAG_LIST, &tag, sizeof(tag));
zsock_setsockopt(fd, SOL_TLS, TLS_HOSTNAME, HUB_HOST, strlen(HUB_HOST));
```

两行都不能省：

- `TLS_SEC_TAG_LIST` 指向 `tls_credential_add()` 注册的内嵌 CA（`hub_ca.inc`，
  由 `gen_ca_inc.py` 从 `hub_ca.pem` 生成）；
- `TLS_HOSTNAME = "120.76.230.17"` 让 mbedTLS 去匹配服务器证书的 **IP SAN**。
  不设它，CA 固定还在，但"只能连这台 VPS"这一层就没了：任何能出示该 CA 签发证书的
  主机都能冒充；中间人若拿到一张同 CA 签的证书也能过。

证书事实：

| 项 | 值 |
|---|---|
| 服务器证书 CN | `120.76.230.17`，SAN 带 IP |
| 服务器证书有效期 | 到 **2029-02-18** |
| CA | 自签 `scau-hub-ca`，到 **2036-11-13** |
| 协议 | TLS 1.2 起；`ECDHE-RSA` + `AES-128-GCM-SHA256` |

CA 有效期比服务器证书长，是刻意的：**换服务器证书不需要动设备**（只要 SAN 与 CA 不变）；
换 CA 才需要重新生成 `hub_ca.inc` 并 OTA 一次——这是一次"用旧通道换新信任锚"的操作，
必须提前做，不能等旧 CA 过期。

### 4.3 镜像签名：私钥不在设备，也不在 VPS

- 私钥：`bootloader/mcuboot/root-rsa-2048.pem`，只在发布机；
- 公钥：构建时 `imgtool getpub` 生成 `mcuboot/zephyr/autogen-pubkey.c`，编进 bootloader；
- 签名：`imgtool sign` 把签名放 TLV，镜像头 `magic=0x96f3b83d`；
- 验签：bootloader 在**启动/交换前**做；失败就不启动候选。

这条锁的意义：**即使 VPS 被完全攻陷、PSK 也泄漏，攻击者仍然造不出能启动的固件**，
除非同时拿到发布机私钥。反过来说，发布机是唯一的高价值目标，必须离线/受限保存。

### 4.4 HMAC：PSK 不上云，规范串两端逐字一致

发布端（`ota_offer.py`）：

```python
canonical = f"{ver}|{size}|{sha}|{nonce}|{force}"
mac = hmac.new(psk.encode(), canonical.encode(), hashlib.sha256).hexdigest()
```

设备端（`ota.c`）：

```c
/* upgrade：ver|size|sha256|nonce|force
 * reboot ：reboot|<nonce>
 * 字段顺序固定、`|` 分隔、十进制无符号、force 归一 0/1、不 trim
 */
ota_hmac_hex(canonical, want);   /* PSA HMAC-SHA256 */
ota_hdr_get_hex(hdr, "X-Auth", got, sizeof(got));
ota_hex_eq(got, want, 64);
```

四个"看起来无所谓、实际会翻车"的点：

1. 字符串里有空格/换行 → 摘要不同；
2. `force` 用 `true/false` 而不是 `0/1` → 摘要不同；
3. sha256 用大写 hex → 摘要不同；
4. 字段顺序换一下 → 摘要不同。

PSK 的位置：

- 设备：编译期默认 `"s3ota-psk-dev-20261115"`（只供开发板开箱用），量产用
  NVS `s3ota/psk` 覆盖（`ota_psk_set()`，先落盘再切内存）；
- 发布端：**必须显式 `--psk` 或 `S3_OTA_PSK`，没有默认值**。静默默认等于把量产密钥
  降级成公开值，这个"不默认"是刻意的；
- VPS：**没有 PSK**。所以 VPS 只能搬 OFFER，不能造 OFFER。

### 4.5 nonce：为什么不能用时间戳

板子没有可信时钟。用 `Date.now()` 会出两个问题：

- 秒级时间戳会回退/重复；
- 毫秒级时间戳在 32 位 `strtoul` 上饱和成 `UINT32_MAX`，之后任何正常 nonce 都
  `<= last`，远程升级永久 403——这个坑真实踩过，只能 USB 救。

本工程的做法是**发号权在 VPS**：

- `POST /v1/nonce/next` 从 sqlite `nonces` 表取 `last + 1` 并写回；
- 设备把每次成功升级的 nonce 写 NVS `s3ota/nonce`；
- 门禁要求 `nonce > g_nonce_last`；
- 加载 NVS 时若发现是 `UINT32_MAX`，判定为"被毫秒时间戳污染"，归零。

还有一条跨通道约束：**局域网推包的 nonce 必须大于云端发过的 nonce**。
云 offer 用过 1795010370 之后，LAN 推包得从它往上取，否则 403。

### 4.6 token：48 B 的设备身份

- 来源：VPS sqlite `devices` 表，`dev_id='s3-0001'` 一行；
- 注入：`portal otoken <48B hex>` → NVS `s3cloud/token`；
- 使用：所有设备侧请求带 `X-Dev-Token`；
- 不回显：`ostat` 只显示 `token:true/false`，日志不打印值；
- 不进源码/不进 git：这是"换一块板要单独注入"的原因，也是产线工位的必要步骤。

token 泄漏的后果要限定：**能 check、能下载固件、能伪造 report，但不能排 OFFER**
（那要 admin token + PSK）。所以它是"身份"不是"升级权"。

### 4.7 威胁模型

| 攻击者 | 能做什么 | 被哪道锁挡住 |
|---|---|---|
| 同网段路人 | 扫到设备、试 `/ota` | HMAC / 口令；公网通道根本不监听 |
| 公网中间人 | 偷看/改 TLS | CA 固定 + IP SAN |
| 拿到 admin token | 排 OFFER | HMAC（无 PSK 算不出 auth） |
| 拿到 dev token | check/download/report | 不能排 OFFER；不能伪造签名 |
| VPS 被攻陷 | 换固件、扣 OFFER | 镜像签名（换包启动不了）；HMAC（造不出合法 OFFER） |
| 发布机被攻陷 | 签名 + PSK + admin 全有 | **无解**；这是最高价值目标，必须隔离 |
| 物理接触设备 | 读 NVS、拆 flash | 不在本 threat model；需要安全启动/加密 flash 才有解 |

**这张表要诚实**：本工程挡的是"公网上的远程攻击"和"VPS 被攻陷"，不挡物理接触，
也不挡发布机失守。

### 4.8 三个"看起来安全、其实不是"的写法

| 写法 | 问题 |
|---|---|
| `TLS_PEER_VERIFY_NONE` / `check_hostname=False` | 等于不校验，中间人随便换证书；公网通道全废 |
| 发布脚本里 `DEV_PSK` 作为默认 | 量产忘传 `--psk` 时静默用公开密钥；本工程改成"缺 PSK 直接失败" |
| admin token 写进仓库/脚本常量 | 拿到仓库的人都能排 OFFER；本工程从 VPS 文件/环境变量读 |

---

## 5. 本项目落地步骤与判据（换板/复刻同样适用）

### 步骤 1：先画分区表，不要先写 OTA 代码

判据：`zephyr.dts` 里能看到 `slot0_partition` / `slot1_partition`，且两者**等大**。
如果没有 scratch，就别选 SCRATCH；如果选了 MOVE，就必须等大。

### 步骤 2：把分区表放到板级 dts

判据：`mcuboot/zephyr/.config` 能编出来，且 bootloader 能找到
`DT_NODELABEL(slot0_partition)`。只在 app overlay 里写 = 迟早分裂。

### 步骤 3：sysbuild 开 mcuboot，显式选模式

```conf
SB_CONFIG_BOOTLOADER_MCUBOOT=y
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET=n
SB_CONFIG_MCUBOOT_MODE_SWAP_USING_MOVE=y
```

判据：`.config` 里 `MOVE=y`、`OFFSET is not set`、`SIGNATURE_TYPE_RSA=y`。
不要看 `mcuboot.conf` 自我安慰。

### 步骤 4：app 侧开 flash / img manager

```conf
CONFIG_BOOTLOADER_MCUBOOT=y
CONFIG_FLASH=y
CONFIG_FLASH_MAP=y
CONFIG_FLASH_PAGE_LAYOUT=y
CONFIG_MCUBOOT_IMG_MANAGER=y
CONFIG_STREAM_FLASH=y
```

判据：`flash_area_open(FIXED_PARTITION_ID(slot1_partition))` 返回 0；
`boot_request_upgrade()` 有符号可链。

### 步骤 5：先打通局域网通道，再上公网

局域网通道把"写槽、校验、切槽"跑通，公网只多一层传输与鉴权。
判据：`POST /ota` 200 → `swap=3` → 重启后 `slot0.ver` 变 → `swap=1`。

### 步骤 6：公网四件套逐个验，不要一把梭

1. TLS：只配 CA + IP SAN，先跑 `check` 看 204/200；
2. token：`portal otoken` 后 `ostat token:true`；
3. HMAC：用 `ota_offer.py` 排一个**等于或低于当前常量**的 OFFER（`force=0`），确认 409；再排新版本，确认 200；
4. nonce：重放同一个 OFFER，确认 403 replay。

**这四步每一步都要有一个"故意失败"的用例**，否则你只测了 happy path。

---

### 步骤 7：差分升级（KDL1，已落地）

全量包 1.37 MB、19 KB/s 要 69 s；相邻版本镜像差异通常只有几 KB，所以增加了一条
"只传补丁、设备端用运行槽旧镜像重建目标镜像"的路径。整包 SHA-256、MCUboot
签名校验、切槽流程全部不变。

**补丁格式**

- 16 B 头：`KDL1`、version、flags、header_size=16、target_size、old_size（小端）。
- 7 B op：`type u8`、`len u16`、`src_off u32`；`0=COPY`、`1=LIT`、`2=END`。
- COPY 从运行槽旧镜像按 `src_off` 读；LIT 直接写补丁里的原始字节；END 后拒绝多余数据。
- 分块用内容定义分块 CDC：`MIN=512`、`MAX=8192`、`MASK=0x7FF`，平均约 2 KB；
  旧块 SHA-1 建索引，新块命中则 COPY，否则 LIT。

**发布端**

```powershell
python tools\ota_push.py --host <ip> push new.signed.bin `
  --delta-base old.signed.bin --delta-out fw.delta.kdl --reboot
```

`ota_push.py` 会生成 `X-Delta: 1`、`X-Target-Size`、`X-Base-Version`、
`X-Base-Sha256`；`Content-Length` 是补丁长度，`X-Sha256` 是**目标整包**摘要。
公网 `ota_offer.py` 也支持 `--delta-base/--delta-out`，远端文件名 `fw-<ver>.delta.kdl`。
`tools\kharon_delta.py` 可单独 `build/apply/info`，build 会在 PC 上 apply 自检目标 SHA。

**设备端**

- `be_begin()` 先算 base，再开目标整包与分段两路 PSA hash；三路同时开会
  `psa_hash_setup failed (-5)`。
- `delta_base_verify()` 按 MCUboot 头算旧镜像长度，**不能扫槽尾**：
  `header_size`、`protect_tlv_size` 在原始头偏移 8/10，`image_size` 用
  `mcuboot_img_header_v1.image_size`，TLV 头在 `header_size+protect+image_size`，
  读 `magic=0x6907` 和 `u16 total`，长度 = 头 + image + TLV。
- `delta_feed()` 流式解析，不缓存整段补丁；COPY 按 1 KB 从 `slot0` 读并写入备用槽。
- 差分强制 `resume=false`；进度分母是 `target_size`，不是补丁长度。

**实测（LAN，Power 热点）**

| 项 | 数值 |
|---|---|
| 基线 184 → 目标 185 | 完整签名文件 1,394,084 B |
| 补丁 | 7,563 B（copy 1,390,317 / lit 3,767，537 个 COPY） |
| `POST /ota` | 200，23.2 s（含设备端重建 1.39 MB 的 flash 读改写） |
| 重启后 | `slot0=0.0.185`、`slot1=0.0.184`、`local_ver=185` |

同配置早期补丁 7,438 B 也成功过一次；旧 184（无 TLS 修复）→新 185（带 TLS 修复）
因为构建差异大，补丁膨胀到 1,059,848 B，说明 CDC 只对"同一构建的相邻版本"有效。

**边界**

- 同一块板、相邻版本；不做跨版本链、不做差分+压缩叠加、不先改 MCUboot。
- 公网通道当前被设备所在网络的 8443/443 出站阻断（`errno=113`），LAN 差分已验证，
  公网差分协议已实现但端到端未验证。
- `BOOT_DOWNGRADE_PREVENTION` 仍未开，属于 bootloader 独立工程。

---

## 6. 真实踩过的坑（12 条）

| # | 现象 | 根因 | 修法 / 判据 |
|---|---|---|---|
| 1 | `mcuboot.conf` 写了 MOVE，编出来是 OFFSET | sysbuild 下该文件不进子工程；默认 choice 是 OFFSET | 用 `SB_CONFIG_MCUBOOT_MODE_*`；以 `.config` 为准 |
| 2 | 升级成功但回滚不成立 | OFFSET 让旧镜像落在 `+0`，不是合法升级包 | 换 MOVE；两槽等大；实测 119→118 |
| 3 | `swap:1` 被当成失败 | 把 `NONE=1` 当布尔 | `1=NONE / 3=PERM / 2=TEST / 4=REVERT` |
| 4 | `Loading image 0 - slot 0` 被当成没换槽 | slot0 是物理主槽 | 看镜像头版本（`slot0.ver`），不看槽号与 `local_ver` |
| 5 | 云 OTA "从来没测过" | `if (!g_token_ok) continue;` 静默跳过，无日志 | 先 `portal otoken`，`ostat token:true` |
| 6 | `portal ocheck` 永远 `busy=1` | 204 提前 return，`st` 停在 check | 收尾收敛到 `cloud_run_once()` |
| 7 | 远程升级永久 403 replay | 页面把毫秒时间戳当 nonce，饱和成 `UINT32_MAX` | VPS 发号；加载时判脏归零 |
| 8 | 云 offer 用过 nonce 后 LAN 推包 403 | 两条通道共用一个 NVS 账本 | LAN 的 nonce 从云 nonce 往上取 |
| 9 | 整片擦除后云 OTA 不工作 | `-Erase` 清了 NVS token / 凭据 | 重配网 + `portal otoken`；烧录默认不加 `-Erase` |
| 10 | 自动签名版本是 0.0.0，门禁拒 | sysbuild 默认 `--version 0.0.0+0` | 发版重签 `--version 0.0.NNN`，并同步 `OTA_LOCAL_VERSION` |
| 11 | `ota_offer.py` 读不出版本 | 它假设 `major==1`（1.NNN），而镜像是 0.0.NNN | 显式 `--ver`，或改解析规则 |
| 12 | `--reboot` 好像没生效/总是重启 | 设备端无条件"装好即重启"，`offer_descr` 没有 `reboot` 字段 | 以 `ota_cloud.c` 收尾为准；发布端字段只是记录 |

另外两个环境级坑（与 OTA 无关但会浪费半天）：

- **打开 COM11 抓串口会复位板子**：USB-Serial/JTAG 重枚举，`boot` 计数 +1、`crash` 不涨；
  不是固件崩，也不是 OTA 失败。
- **`Get-Content` 读大文件会骗人**：`merge-s3-wifi-portal-plan.md` 里有 NUL 字节，
  `Read` 整文件会失败、`Grep` 报 binary；用 `[IO.File]::ReadAllText` 读。

---

## 7. 还没做完的事

按优先级，且都写明"为什么现在不做"：

1. **真掉电测试没做。** 当前是 RTS 复位打断，不是可编程电源切断。
   MOVE 的掉电续做要靠真掉电才能完全证明。
2. **差分升级已落地 LAN，公网端到端未验。** 同构建 184→185 补丁 7.5 KB、
   设备端 23 s 完成；公网 8443/443 在测试网络被阻断，协议已实现但没跑通。
   真实功能版本差异（不是只改版本头/诊断代码）的补丁率还没批量统计。
3. **密钥轮换没有流程。** PSK 换一次要所有设备重注；签名私钥轮换要改 bootloader 公钥
   （等于一次"带新信任锚的 OTA"）。目前只有"换 CA 要提前做"的结论，没有自动化。
4. **发布机是单点。** 私钥 + PSK + admin token 都在同一台 PC 上；
   真要量产，应拆成"签名机（离线）+ 发布机（联网）"。
5. **`reboot` 字段漂移。** 发布端写了，设备端没解析；要么删字段，要么让设备端按字段决定。
6. **没有 flash encryption / secure boot v2。** 镜像是明文落盘，拆 flash 就能读；
   签名只保证"不会被换成别的能启动的包"，不保证"读不到"。要补这两项，
   需要 eFuse 烧写与密钥托管流程，属于产线级改造，不在本轮范围。
7. **MCUboot 侧未开 `BOOT_DOWNGRADE_PREVENTION`。** 应用侧门禁已经改为运行镜像头基准，
   但直接绕过应用写一个更老的签名镜像仍能启动；量产前应补 bootloader 降级保护与安全计数器。

---

## 附 A：文件清单（本分析涉及的真实文件）

```
应用：
  applications/esp32s3/kharon_lcd/
    sysbuild.conf                     SB_CONFIG_BOOTLOADER_MCUBOOT / MOVE
    prj.conf                          FLASH / IMG_MANAGER / TLS / PSA
    src/l0/ota.c                      写槽后端、门禁、续传、arm_upgrade、自证窗口
    src/l0/ota.h                      OTA_LOCAL_VERSION / OTA_SLOT_MAX_BYTES / 协议注释
    src/l0/ota_cloud.c                公网拉取：TLS / check / offer / download / report
    src/l0/ota_cloud.h                对外接口
    src/l0/hub_ca.pem / hub_ca.inc    证书固定（PEM 与生成的头文件）
    src/l0/ops.c                      复位原因、崩溃计数、干净退出标记
    src/l1/api_dev.c                  /api/ota/slots、/api/ota/revert
    src/l1/shell_cmds.c               portal otoken / ocheck / ostat / drop

板级：
  kharon-boards/boards/espressif/esp32s3_korvo/
    partitions_kharon_16m.dtsi        16 MB 分区表
    esp32s3_korvo_procpu.dts         板级 dts（include 上面的分区表）

组件：
  elab-app-common/include/ota_engine.h  协议原语 + 门禁 + backend + 会话
  elab-app-common/src/ota_engine.c      平台无关实现
  elab-app-common/test/test_ota_engine.c 主机 45 条断言

发布端：
  tools/zephyr/ota_offer.py           scp + nonce + HMAC + OFFER
  tools/zephyr/hub_ca.pem             发布端也做证书固定
  tools/zephyr/gen_ca_inc.py          把 PEM 转成 C 头文件
  bootloader/mcuboot/root-rsa-2048.pem  签名私钥（只在发布机）

云端：
  /opt/hub/cloudhub.py               TLS 服务 + 8 个端点 + sqlite
  /opt/hub/data/hub.db               devices / offers / nonces / reports
  /opt/hub/fw/fw-<ver>.signed.bin    固件目录
```

## 附 B：命令速查

> 构建/签名命令在 `zephyr-workspace` 根执行；`ota_offer.py` 在 `kharon-ide` 根执行。

```powershell
# 构建（sysbuild，产物在 build/esp32s3/kharon_lcd/<variant>）
pwsh .work/kharon_build.ps1 -Variant g4 -Pristine

# 看实际分区 / mcuboot 模式
Select-String -LiteralPath build\esp32s3\kharon_lcd\g4\kharon_lcd\zephyr\zephyr.dts -Pattern 'partition@'
Select-String -LiteralPath build\esp32s3\kharon_lcd\g4\mcuboot\zephyr\.config -Pattern 'BOOT_SWAP_USING|BOOT_SIGNATURE'

# 发版重签（版本必须与 OTA_LOCAL_VERSION 同步）
python bootloader/mcuboot/scripts/imgtool.py sign `
  --version 0.0.169 --header-size 0x20 --slot-size 6291456 --align 4 `
  --key bootloader/mcuboot/root-rsa-2048.pem `
  build\esp32s3\kharon_lcd\g4\kharon_lcd\zephyr\zephyr.bin `
  .work\kharon_v169.signed.bin

# 云发布
python tools/zephyr/ota_offer.py build\esp32s3\kharon_lcd\g4\kharon_lcd `
  --ver 169 --dev s3-0001 --psk <PSK> --admin <ADMIN> --reboot --wait-report 120

# 设备侧
portal otoken <48B hex>
portal ocheck
portal ostat
curl "http://10.115.126.238/api/ota/slots?k=s3portal123"
```

## 附 C：与项目内其他文档的关系

| 文档 | 它回答的 | 本文补充/校正的 |
|---|---|---|
| [`merge-s3-wifi-portal-plan.md`](merge-s3-wifi-portal-plan.md) | 为什么要把 portal 合进来：16 MB 分区、PSRAM、IO 归属、构建切换的前置决策 | 合并**落地后**的实际分区、mcuboot 产物、trailer 字节、公网链路与实机数字 |
| [`../README.md`](../README.md) | 硬件接线、屏/触摸/灯/按键、`portal` 命令 | 升级体系总览、构建变体、OTA 验收口径；README 只留入口，细节放本文 |

**一句话收尾：**

> flash 布局决定"能不能放两个镜像"，mcuboot 决定"换不换、怎么换"，
> 公网通道决定"谁能让你换"。三件事各自成立，OTA 才成立；
> 任何一件靠"默认值"或"看起来对"，都会在掉电、回滚或公网攻击时暴露。

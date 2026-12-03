# AT32F421 → STM32F411（Zephyr）车载热管理风机 CAN 节点移植方案

> 版本 v0.3（2026-12-03）
> 基线：`C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace`（Zephyr 4.5.99 / west 1.5.0）
> 参照：`C:\Users\xiao1\Desktop\AT32\AT32F421G8U7_WorkBench`（AT32 原工程，含 SguanESC、OTA core、CAN 补齐计划）
> 目标：在 WeAct Blackpill F411CE 上用 Zephyr 复刻 BLDC 风机控制节点，上位机经 CAN 总线升级。

---

## 0. 一页结论

| 项 | 结论 |
|---|---|
| 已确认 | 板子 = **WeAct Blackpill F411CE**；调试日志 = **USART1 重映射 PB6/PB7**；OTA = **自研 IAP（A/B + Backup）**；CAN 收发器 = **TJA1050** |
| 关键修正 | **TJA1050 只是 CAN 收发器（PHY），不是 CAN 控制器**。F411 没有片上 CAN，UART 的 TX/RX 也不是 CAN 的 TXD/RXD；现在的“PA3/PA2 ↔ TJA1050 ↔ PCAN”在协议层跑不通 |
| 必须补的硬件 | 一颗 **MCP2515（SPI CAN 控制器）**，与现有 TJA1050 组成完整节点；若你手上是“MCP2515 + TJA1050 二合一模块”，则直接用它，不用再买 |
| 接线变化 | TJA1050 的 TXD/RXD 从 F411 的 PA3/PA2 上拆下，改接 MCP2515 的 TXCAN/RXCAN；F411 通过 **SPI3** 访问 MCP2515。PA2/PA3 释放出来做 ADC |
| 能不能做 | **能做**，且补 MCP2515 后 ISO-TP / UDS / TEC-REC / Bus-Off / ID 过滤全部回到固件，简历里的技术点都能落地 |
| 预计工期 | 11–13 人日（M0–M6） |
| 最大风险 | 误以为 TJA1050 能直接接 UART；以及 MCP2515 模块的电平/晶振差异（见 §4.4） |
| 本期不做 | CAN FD、真实整车多节点、AUTOSAR E2E、ISO 14229 一致性认证、量产级 Seed/Key |

### 0.1 为什么 UART 不能直连 TJA1050（必须先对齐的物理事实）

| 信号 | TJA1050 是什么 | F411 的 UART 是什么 |
|---|---|---|
| TXD | CAN 控制器的**串行位流输入**（已含位填充/CRC/仲裁结果） | 异步字节流（起始位+8 数据位+停止位） |
| RXD | CAN 控制器的**串行位流输出**（差分比较后的位流） | 异步字节流 |
| CANH/CANL | 差分总线 | 不适用 |

- TJA1050 内部只有收发器：把 TXD 的位流变成差分电平，把总线差分变回 RXD 位流；**仲裁、CRC、ACK、位填充、错误计数都不在它里面**。
- 直接把 UART 的 TX 接到 TXD：总线上出现的是“字节帧”而不是 CAN 帧；PCAN 会报 form/stuff/CRC 错误，永远收不到有效报文。
- 所以：**必须有 CAN 控制器**。F411 没有，只能外挂 MCP2515（SPI），或换一个“内含 MCU+CAN 控制器”的 UART-CAN 桥模块。

### 0.2 能力边界

```
PC ── PCAN ── CAN 总线 ── TJA1050 ── MCP2515 ── SPI3 ── F411
                              ↑            ↑
                         收发器(PHY)   控制器(协议/过滤/TEC/REC)
```

- 补 MCP2515 后：F411 是真正的 CAN 节点，CAN ID、过滤器、ISO-TP、UDS、Bus-Off 都在固件控制。
- 不补 MCP2515：只能换“UART-CAN 桥模块”（协议由模块定），或放弃 CAN；软件模拟 CAN 在 500 kbps + 20 kHz 电机环下不可行（附录 A）。

---

## 1. 调研结论（带证据）

### 1.1 环境与工具链

| 项 | 实测结果 |
|---|---|
| west | `v1.5.0`，topdir = `C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace` |
| Zephyr | `VERSION 4.5.99`；`west boards` 可见 `blackpill_f411ce` / `nucleo_f411re` / `stm32f411e_disco` |
| 交叉编译器 | `arm-none-eabi-gcc 13.3.1`（GNU Tools for STM32 13.3.rel1） |
| OpenOCD | `C:\xpack-openocd-0.12.0-7\bin\openocd.exe`（0.12.0） |
| Python | 3.13.18；`pyserial 3.5` 已装；**`python-can` 未安装**（M6 前 `pip install python-can`） |
| 现有串口 | DAPLink CDC 在 `COM10`（VID_0D28&PID_0204），可作调试日志口 |

### 1.2 基线构建（已验证）

```
west build -b blackpill_f411ce applications/stm32f4/f411_breath -d .work/plan_f411_breath --pristine always
FLASH: 25,540 B / 512 KB (4.87%)
RAM:    5,568 B / 128 KB (4.25%)
text 25,424 / data 112 / bss 5,459
```

结论：Zephyr 最小应用约 25 KB；512 KB Flash / 128 KB RAM 对“电机 + MCP2515 + UDS + OTA”余量充足。

### 1.3 Zephyr 侧可用能力

| 能力 | 位置 / 配置 | 用途 |
|---|---|---|
| MCP2515 驱动 | `zephyr/drivers/can/can_mcp2515.c`；`CONFIG_CAN_MCP2515` | SPI 访问、INT 线程、16 组软件滤波、`get_state`、状态变更回调、`can_calc_timing` |
| ISO-TP | `zephyr/subsys/canbus/isotp`；`CONFIG_ISOTP` | SF/FF/CF/FC、BS/STmin、超时；可直接复用 |
| CAN 示例 | `samples/drivers/can/counter`、`samples/subsys/canbus/isotp` | 收发/绑定参考 |
| UART 异步 | `CONFIG_UART_ASYNC_API`（STM32 DMA + RX 超时） | 调试日志；不阻塞主循环 |
| F411 引脚复用 | `modules/hal/stm32/dts/st/f4/stm32f411c(c-e)ux-pinctrl.dtsi` | 已确认 `tim1_*`、`spi3_*`、`usart1_tx_pb6/rx_pb7`、`adc1_in1..in9` 全部存在 |

### 1.4 原工程可复用资产

| 资产 | 位置 | 复用方式 |
|---|---|---|
| 电机算法核心 | `SguanESC/`（SguanESC.c、PLL、PID、LPF、SWPWM） | 纯浮点数学；只替换 `UserData_Function.h` 的 10 个钩子 |
| 电机参数 | `UserData_Motor.h` / `UserData_Parameter.h` | 极对数 7、母线 24 V、PID/PLL 参数，按实机改 |
| OTA 纯 C 核心 | `ota/core/` | 协议、CRC32、续传偏移、状态机原样复用；只改 Flash 布局常量 |
| 传输抽象 | `ota/core/ota_transport.h` | 新增 `Transport_CAN` 实例即可，协议层零改动 |
| 上位机 | `tools/iap_host_tool/` | 把“串口字节流”换成“CAN 帧字节流”，IAP 状态机复用 |
| CAN 需求基线 | `docs/CAN功能补齐-可执行计划.md` | 报文 ID、DBC、UDS 服务、验收条目沿用并适配 |

### 1.5 关键硬件事实

1. **STM32F411 无片上 CAN**（无 bxCAN/FDCAN）。
2. **TJA1050 是收发器**：TXD/RXD 是位流，不是 UART；不能替代控制器。
3. **F411 只有 TIM1 一个高级定时器**，三相互补六路只能落 `PA8/PA9/PA10 + PB13/PB14/PB15`；PA9/PA10 与 USART1 默认脚冲突 → 日志改 PB6/PB7。
4. **PA2/PA3 在 MCP2515 方案下释放**，正好补 ADC 缺口（避开 PA4–PA7 的 SPI Flash 焊盘和 PA0 按键）。
5. F411CE 512 KB Flash 扇区为 `16K×4 + 64K×1 + 128K×3`；续传页按 16 KB。

### 1.6 TJA1050 引脚与接法

| TJA1050 引脚 | 名称 | 接到 |
|---|---|---|
| 1 | TXD | MCP2515 **TXCAN** |
| 2 | GND | 地 |
| 3 | VCC | 5 V（TJA1050 是 5 V 器件） |
| 4 | RXD | MCP2515 **RXCAN** |
| 5 | VREF | 悬空（不清洗） |
| 6 | CANL | 总线 CAN_L |
| 7 | CANH | 总线 CAN_H |
| 8 | S | 接 GND = 正常高速模式；接高 = silent |

> 关键：**TXD/RXD 只接 MCP2515，不接 F411 的 UART**。你现在接在 PA3/PA2 上的两根线要移到 MCP2515 的 TXCAN/RXCAN。

---

## 2. 目标与范围

### 2.1 要做

- 三相六路互补 PWM（TIM1，硬件死区），无感六步换相 + PLL 位置估算 + PID 速度环。
- 20 kHz 高速环挂 TIM1 更新中断；初始化/遥测/日志/诊断全部落线程，ISR 内不打日志。
- **MCP2515 + TJA1050** CAN 节点：SPI3、500 kbps、中断接收、16 组硬件滤波。
- DBC 信号层：0x080 周期 10 ms、0x100 命令解析、0x180 事件；counter + CRC8。
- 总线故障管理：TEC/REC 监控、Bus-Off 检测与自动恢复、命令超时降级、DTC + 快照。
- ISO-TP + UDS 子集（0x10/0x14/0x19/0x22/0x27/0x2E/0x31/0x3E）。
- 自研 IAP Bootloader：A/B + Backup，CAN 传输，偏移续传、CRC32、ACK/NAK、异常回滚。
- python-can 上位机：扫描、DBC 解析、UDS 请求、CAN 升级、回归。
- 调试日志 USART1(PB6/PB7)，SWD/OpenOCD 烧录调试。

### 2.2 不做 / 降级

- 不做 CAN FD。
- 不接真实整车，只做“1 节点 + 1 个 PCAN”台架。
- UDS 安全访问为演示级算法，不声称通过 ISO 14229 一致性测试。
- E2E 为 counter + CRC8 简化版，不等价 AUTOSAR E2E Profile。
- 不保留 AT32 台架的 555 电位器调速输入（改 CAN 目标转速）。

---

## 3. 系统架构

```
┌──────────────────────────── PC (Windows) ────────────────────────────┐
│  python-can (PCAN-USB, 500k)                                          │
│  ├─ can_diag.py   扫描 / DBC 解析 / UDS 请求                          │
│  └─ can_ota.py    触发升级 / 断点续传 / CRC 校验 / 进度                │
│  OpenOCD 0.12 + DAPLink：烧录 Boot/App、SWD 调试                       │
│  DAPLink CDC (COM10) ←→ USART1(PB6/PB7) 调试日志                       │
└───────────────┬───────────────────────────────────────────────────────┘
                │ CAN_H / CAN_L（双绞，120Ω×2）
┌───────────────┴──────────── TJA1050 ──────────────────────────────────┐
│  收发器：TXD/RXD 位流 ↔ 差分总线；无协议逻辑                          │
└───────────────┬───────────────────────────────────────────────────────┘
                │ TXD / RXD
┌───────────────┴──────────── MCP2515 ──────────────────────────────────┐
│  CAN 控制器：位定时、仲裁、CRC、ACK、16 组滤波、TEC/REC、Bus-Off       │
└───────────────┬───────────────────────────────────────────────────────┘
                │ SPI3 (PB3/4/5) + CS(PA15) + INT(PB12)
┌───────────────┴──────────── STM32F411CE (Zephyr) ─────────────────────┐
│                                                                       │
│ 线程/中断分层（数字越小越优先）                                        │
│  TIM1_UP ISR (20 kHz)  ① ADC 注入 ② SguanESC_High_Loop ③ 换相          │
│  mcp2515 INT thread    收帧 → 按 ID 分发（驱动内）                     │
│  can_rx thread         0x100 解析 / DBC 解包 / 更新 last_cmd_ms        │
│  uds_server thread     ISO-TP 0x7E0/0x7DF → UDS                        │
│  can_tx thread         10 ms 0x080 / 事件 0x180                        │
│  safety thread         100 ms：链路状态、超时、DTC、安全转速            │
│  main / idle           初始化、日志、OTA 触发检查                      │
│                                                                       │
│ 电机：SguanESC 核心（PLL/PID/LPF/SWPWM）+ esc_port 十个钩子            │
│ 存储：NVS(64K) 存 DTC/参数；meta(16K) 存升级状态；A/B/backup 各 128K    │
└───────────────────────────────────────────────────────────────────────┘
```

### 3.1 线程与中断预算

| 执行体 | 频率 | 预算 | 约束 |
|---|---|---|---|
| TIM1_UP ISR | 20 kHz（50 µs） | ≤25 µs（50% CPU） | 只做 ADC + 电机核心 + 换相；不打日志、不发 SPI |
| mcp2515 INT 线程 | 事件驱动 | ≤200 µs/帧 | Zephyr 驱动内部线程，栈 1024 |
| can_rx 线程 | 事件驱动 | ≤200 µs/帧 | 0x100 解析、DBC |
| uds_server | 事件驱动 | ≤5 ms/请求（擦除类回 0x78） | 阻塞收 |
| can_tx | 10 ms + 事件 | ≤1 ms | 抖动 <1 ms |
| safety | 100 ms | ≤2 ms | 链路状态、DTC、降级 |

---

## 4. 硬件设计

### 4.1 板子

- **WeAct Blackpill F411CE**（STM32F411CEU6，96 MHz 运行，512 KB / 128 KB）。
- 调试：SWD（PA13/PA14）+ DAPLink；OpenOCD `interface/cmsis-dap.cfg` + `target/stm32f4x.cfg`。

### 4.2 最终引脚表（MCP2515 + TJA1050）

| 功能 | 引脚 | 说明 | 冲突/备注 |
|---|---|---|---|
| TIM1_CH1 / CH1N | PA8 / PB13 | A 相高/低 | PB13 与 SPI2 冲突 → SPI2 不启用 |
| TIM1_CH2 / CH2N | PA9 / PB14 | B 相高/低 | PA9 与 USART1 默认 TX 冲突 → 日志改 PB6 |
| TIM1_CH3 / CH3N | PA10 / PB15 | C 相高/低 | PA10 与 USART1 默认 RX 冲突 → 日志改 PB7 |
| USART1_TX / RX（调试） | PB6 / PB7 | 115200，接 DAPLink CDC | 与板级 `pwm4`（TIM4 CH1/CH2）冲突 → `&pwm4` 必须 disabled |
| SPI3_SCK | PB3 | MCP2515 SPI 时钟 | PB3 是 JTDO；SWD 模式下可用 |
| SPI3_MISO | PB4 | MCP2515 SO | — |
| SPI3_MOSI | PB5 | MCP2515 SI | — |
| MCP2515 CS | PA15 | GPIO 片选 | PA15 是 JTDI；SWD 模式下可用 |
| MCP2515 INT | PB12 | EXTI 下降沿 | 与 SPI2_NSS 冲突 → SPI2 不启用 |
| MCP2515 RST | 3V3 | 上电复位；可选 GPIO | 不占用 PB2（BOOT1） |
| ADC Ua | PA2 | ADC1_IN2 | 原 UART 脚释放 |
| ADC Ub | PA3 | ADC1_IN3 | 原 UART 脚释放 |
| ADC Uc | PB0 | ADC1_IN8 | — |
| ADC VBUS | PB1 | ADC1_IN9 | — |
| ADC Ibus（可选） | PA1 | ADC1_IN1 | 与按键 PA0 无关 |
| LED | PC13 | 状态指示 | — |
| USB | PA11 / PA12 | 可选 CDC 控制台 | 与 ADC/PWM 无冲突 |

**ADC 为什么这样排**：PA2/PA3/PB0/PB1/PA1 全部避开 PA4–PA7（SPI Flash 焊盘）和 PA0（按键），不需要再纠结板载 Flash 是否贴片；这是补 MCP2515 之后顺手解决的引脚问题。

### 4.3 MCP2515 + TJA1050 接线

```
F411 SPI3_SCK  PB3 ──→ MCP2515 SCK
F411 SPI3_MISO PB4 ←── MCP2515 SO
F411 SPI3_MOSI PB5 ──→ MCP2515 SI
F411 CS        PA15 ──→ MCP2515 CS
F411 INT       PB12 ←── MCP2515 INT
F411 3V3 ────────────→ MCP2515 VDD（若模块支持 3.3 V）
F411 GND ────────────→ MCP2515 GND

MCP2515 TXCAN ──→ TJA1050 TXD (pin 1)
MCP2515 RXCAN ←── TJA1050 RXD (pin 4)
TJA1050 CANH ──→ PCAN CANH
TJA1050 CANL ──→ PCAN CANL
TJA1050 S ──→ GND（正常模式）
```

- **原来的 PA2/PA3 两根线要拆掉**：它们不再是 CAN 接口，改作 ADC。
- 若你手上是“MCP2515 + TJA1050 二合一模块”：模块内部已经接好 TXCAN/RXCAN，你只需要接 SPI + CS + INT + 电源，**不要**再把模块的 TX/RX 接 F411。
- 若你手上只有 TJA1050 小板：需要单独一颗 MCP2515（DIP-18/SOIC-18）或一块 MCP2515 模块，按上表飞线。

### 4.4 电平、晶振与终端电阻（容易踩坑）

| 项 | 注意 |
|---|---|
| TJA1050 供电 | **5 V**；RXD 输出是 5 V 电平 |
| MCP2515 供电 | 5 V 或 3.3 V 均可（2.7–5.5 V）；但 **RXCAN 输入不能超过 VDD** |
| 推荐 | 用带 5 V 稳压 + 电平转换的“MCP2515+TJA1050 模块”，F411 只接 3.3 V SPI；或 MCP2515 用 3.3 V、TJA1050 用 5 V，但 TJA1050 RXD→MCP2515 RXCAN 必须加电平转换/分压 |
| 晶振 | MCP2515 模块常见 8 MHz；DT 里写 `clock-frequency = <8000000>`，由 `can_calc_timing` 自动算 CNF，不手写 |
| SPI 速率 | 建议 4–6 MHz（MCP2515 上限 10 MHz，留余量） |
| 终端电阻 | 总线两端各 120 Ω（模块 + PCAN），合计 60 Ω；不要并第三个 |
| 共地 | F411、MCP2515、TJA1050、PCAN 必须共地 |

> 如果你只有 TJA1050、没有 MCP2515：**不要**尝试 UART 直连，也不要软件模拟 CAN；直接买一块 MCP2515 模块（约 10–20 元），这是成本最低、风险最小的路径。

### 4.5 与 AT32 原平台的差异

| 项 | AT32F421G8U7 | STM32F411CE（本方案） | 影响 |
|---|---|---|---|
| 主频 | 120 MHz | 96 MHz | 40 kHz 环余量下降 → 推荐 20 kHz |
| CAN | 外挂 MCP2515（SPI） | 外挂 MCP2515（SPI）+ TJA1050 | 基本一致；引脚改 SPI3 |
| Flash/RAM | 64 KB / 16 KB | 512 KB / 128 KB | 分区 48K Boot + 2×128K + 128K backup |
| 高级定时器 | TMR1 | TIM1（唯一） | 六路引脚固定，PA9/PA10 冲突 |
| 擦除粒度 | 1 KB 页 | 16/64/128 KB 扇区 | 续传页 = 16 KB |
| 调试串口 | PB6/PB7 | 默认 PA9/PA10 | 重映射 PB6/PB7 |

---

## 5. Flash / RAM 分区

| 区域 | 扇区 | 起始地址 | 大小 | 用途 |
|---|---|---|---|---|
| Boot | 0–2 | `0x08000000` | 48 KB | Zephyr Bootloader：CAN 驱动 + OTA 状态机 + 安装/回滚 |
| Meta | 3 | `0x0800C000` | 16 KB | 升级元数据双缓冲 |
| NVS | 4 | `0x08010000` | 64 KB | DTC、快照、可写参数 |
| Slot A | 5 | `0x08020000` | 128 KB | 运行槽（App 链接地址） |
| Slot B | 6 | `0x08040000` | 128 KB | 下载/暂存槽 |
| Backup | 7 | `0x08060000` | 128 KB | 旧镜像备份，用于回滚 |

```
0x08000000 ┌──────────────┐
           │ Boot 48K     │  sectors 0-2
0x0800C000 ├──────────────┤
           │ Meta 16K     │  sector 3
0x08010000 ├──────────────┤
           │ NVS 64K      │  sector 4
0x08020000 ├──────────────┤
           │ Slot A 128K  │  sector 5  ← App 运行地址
0x08040000 ├──────────────┤
           │ Slot B 128K  │  sector 6  ← OTA 暂存
0x08060000 ├──────────────┤
           │ Backup 128K  │  sector 7
0x0807FFFF └──────────────┘
```

### 5.1 升级元数据（Meta，双缓冲 + CRC）

```c
typedef struct {
    uint32_t magic;        /* 'K','H','A','O' = 0x4F41484B */
    uint16_t seq;
    uint8_t  active_slot;  /* 0=A, 1=B */
    uint8_t  pending;      /* 0=none,1=ready,2=upgrading,3=installing,4=verify_fail */
    uint32_t offset;       /* 已写入 staging 槽字节数（16 KB 对齐） */
    uint32_t image_len;
    uint32_t image_crc32;
    uint8_t  confirmed;
    uint8_t  boot_count;
    uint16_t reserved;
    uint32_t crc32;
} ota_meta_t;
```

- 4 条 4 KB 记录轮换；写满整扇区擦除并回写最新记录（升级/确认是低频事件）。
- NVS 独占 64 KB 扇区，DTC/参数不与 Meta 抢擦除。

### 5.2 断点续传粒度

- F411 最小擦除 16 KB → **续传页 = 16 KB**，不是 AT32 的 1 KB。
- 掉电在页中途：`offset` 回退到该页起点，重擦重写。
- 上位机 `QUERY_OFFSET` 返回页数，从 `pages × 16 KB` 继续。

### 5.3 RAM 预算（128 KB）

| 用途 | 预算 |
|---|---|
| Zephyr 内核 + 驱动 + 线程栈 | ~30 KB |
| MCP2515 驱动 + 16 组滤波 | ~2 KB |
| ISO-TP 缓冲（8×128 B） | ~4 KB |
| UDS 会话/响应 | ~2 KB |
| 电机库结构体 + 浮点中间量 | ~2 KB |
| Boot 安装 16 KB 扇区拷贝缓冲 | 16 KB（Boot 镜像内） |
| NVS / 日志 | ~8 KB |
| 余量 | ≥60 KB |

---

## 6. 固件分层与模块清单

```
应用/业务     can_signal(DBC)   safety(超时/降级)   dtc_store   uds_server   ota_app_hook
                ↑
服务          isotp(Zephyr)   ←→   Zephyr CAN API (can_mcp2515)
                ↑
驱动          usart1_dma(异步)   bldc_pwm(TIM1 LL)   bldc_adc(ADC1 注入)   spi3(MCP2515)
                ↑
内核/芯片     Zephyr kernel / STM32 LL / NVS / flash_area
```

| 模块 | 文件（建议） | 职责 | 来源 |
|---|---|---|---|
| `esc_core` | `motor/SguanESC*.c/h` | PLL/PID/LPF/六步换相/状态机 | 原样拷贝 |
| `esc_port` | `motor/esc_port.c` | 原 `UserData_Function.h` 的 10 个钩子 | 新写 |
| `bldc_pwm` | `motor/bldc_pwm.c` | TIM1 中心对齐、六路互补、死区、逐相 force-low、更新中断 | 新写（LL） |
| `bldc_adc` | `motor/bldc_adc.c` | ADC1 注入 4 通道，TIM1 触发 | 新写（LL） |
| `can_signal` | `app/can_signal.c` | DBC 打包/解析、counter+CRC8 | 新写 |
| `safety` | `app/safety.c` | 命令超时、总线状态、安全转速、DTC | 新写 |
| `dtc_store` | `app/dtc_store.c` | DTC + 快照写 NVS | 新写 |
| `uds_server` | `app/uds_server.c` | 0x10/0x14/0x19/0x22/0x27/0x2E/0x31/0x3E + NRC | 新写 |
| `transport` | `common/transport.c` + `transport_can.c` | 五函数指针抽象 | 改写原 `ota_transport` |
| `ota_core` | `common/ota_core/*` | 协议帧、CRC32、状态机、偏移 | 原样拷贝 |
| `ota_meta` | `common/ota_meta.c` | Meta 记录读写/双缓冲 | 新写 |
| `boot_main` | `boot/main.c` | 启动决策、OTA 服务循环、跳转 | 新写 |
| `install` | `boot/install.c` | Backup/A/B 安装、续装、回滚 | 新写 |
| 上位机 | `tools/isotp_lite.py`、`can_diag.py`、`can_ota.py`、`regress.py` | 诊断/升级/回归 | 改写原 `iap_host_tool` |

### 6.1 目录规划

```
zephyr-workspace/applications/stm32f4/f411_fan_node/
├── README.md
├── common/
│   ├── ota_core/                  # 从 AT32 ota/core 拷贝
│   ├── ota_meta.c/.h
│   └── transport.c/.h
├── app/
│   ├── CMakeLists.txt
│   ├── prj.conf
│   ├── boards/blackpill_f411ce.overlay
│   └── src/
│       ├── main.c
│       ├── app/{can_signal,safety,dtc_store,uds_server,ota_app_hook}.c
│       └── motor/{esc_port,bldc_pwm,bldc_adc}.c + SguanESC/
├── boot/
│   ├── CMakeLists.txt
│   ├── prj.conf
│   ├── boards/blackpill_f411ce.overlay
│   └── src/{main,install}.c
├── dbc/fan_node.dbc
├── tools/{isotp_lite.py,can_diag.py,can_ota.py,regress.py}
└── docs/{pinmap.md, ota_flow.md, test-log/}
```

---

## 7. 关键设计

### 7.1 三相互补 PWM（TIM1 LL 驱动）

- 中心对齐，20 kHz：96 MHz / (20 kHz × 2) = 2400，ARR=2399。
- 六路 CH1/2/3 + CH1N/2N/3N；`LL_TIM_OC_SetDeadTime()` 默认 1 µs（宏可调，按栅极驱动定）。
- 逐相接口（对齐 SguanESC）：
  - 使能：PWM mode 1 + CCR；
  - 失能/浮空：`FORCE_LOW`（CHx 与 CHxN 全关）；
  - 全局 `MOE` 控制。
- 更新中断调用 `SguanESC_High_Loop()`；ADC 注入由 TIM1 TRGO/CC4 触发。
- 不用 Zephyr `pwm` 驱动：没有运行中 force-low 接口，且其锁/状态机会打断 50 µs 环。

### 7.2 控制环与前后台

- 20 kHz 高速环：ADC 注入完成 → 读 4 通道 → `SguanESC_High_Loop()`。
- 1 kHz 低速环：`SguanESC_Low_Loop()` 放 `k_timer` 或专用线程。
- ISR 内只置位/读写固定结构；日志、CAN、UDS 全在线程。
- 用 DWT CYCCNT 实测 ISR 时长，目标 <25 µs。

### 7.3 MCP2515 驱动与配置

**devicetree（示意）**

```dts
&spi3 {
    status = "okay";
    cs-gpios = <&gpioa 15 GPIO_ACTIVE_LOW>;
    pinctrl-0 = <&spi3_sck_pb3 &spi3_miso_pb4 &spi3_mosi_pb5>;
    pinctrl-names = "default";

    can0: can@0 {
        compatible = "microchip,mcp2515";
        reg = <0>;
        spi-max-frequency = <6000000>;
        clock-frequency = <8000000>;
        bus-speed = <500000>;
        sample-point = <875>;   /* 87.5%，按 8 MHz/16 TQ 计算 */
        int-gpios = <&gpiob 12 GPIO_ACTIVE_LOW>;
        status = "okay";
    };
};
```

- `CONFIG_CAN=y`、`CONFIG_CAN_MCP2515=y`、`CONFIG_CAN_AUTO_BUS_OFF_RECOVERY=y`（若可用）、`CONFIG_ISOTP=y`。
- CS 用 `cs-gpios` 由 SPI 子系统控制；INT 用 `int-gpios`，驱动内部线程等待。
- 16 组滤波：0x100（命令）、0x7E0（UDS 物理）、0x7DF（功能寻址）；其余默认 RXB0/RXB1 不收。
- 500 kbps、采样点 87.5%、SJW=1 TQ；实际 CNF 由 `can_calc_timing()` 写寄存器，不手写 0x40/0x9A/0x02。
- 发送用 `can_send()` 带 `K_MSEC(5)` 超时；失败计数进 DTC 上下文。

### 7.4 CAN 报文与 DBC

| 报文 | ID | 方向 | 周期 | 信号（Intel 小端） |
|---|---|---|---|---|
| `Fan_Status` | `0x080` | 节点→整车 | 10 ms | rpm(0/16,1)、current(16/16,0.01)、temp(32/8,off −40)、state(40/8)、vbus(48/8,0.5)、fault_flags(56/8) |
| `Fan_Cmd` | `0x100` | 整车→节点 | 事件/20 ms | target_rpm(0/16,1)、enable(16/1)、mode(17/2)、counter(24/4)、crc8(32/8) |
| `Fan_Fault` | `0x180` | 节点→整车 | 事件 + 100 ms | dtc(0/16)、status(16/8)、snapshot(24/32) |
| UDS 物理 | `0x7E0/0x7E8` | 双向 | 事件 | ISO-TP |
| UDS 功能 | `0x7DF` | 整车→节点 | 事件 | ISO-TP |
| OTA（Boot） | `0x7A0/0x7A8` | 双向 | 事件 | ISO-TP + `0xAA` 协议 |

- 接收：硬件滤波 + 软件二次校验；`can_rx` 线程按 ID 分发。
- 发送：`can_tx` 线程 + 10 ms `k_timer`；队列满丢最旧并计数。
- 状态跳变：保存上一 state，变化即置 event flag，下一轮先发 0x180/0x080。
- counter + CRC8（0x1D，覆盖前 4 字节）：连续 5 帧失败置 `0xC101`。

### 7.5 命令超时与降级

- `last_cmd_ms` 由 0x100 更新；`safety` 每 10 ms 检查：
  - >50 ms：`Sguan.Func_Set_Velocity(SAFE_SPEED)`（默认 3000 rpm，NVS 可配），置 `0xC100`，state=DEGRADED；
  - 恢复后不自动加速，必须收到 `enable=1` 的新命令才退出降级。

### 7.6 总线故障：TEC/REC、Bus-Off 与恢复

- Zephyr `can_get_state()` 可拿 `CAN_STATE_ERROR_ACTIVE / ERROR_PASSIVE / BUS_OFF`；状态变更回调注册到 `can_add_state_change_filter`（按驱动能力）。
- TEC/REC 精确值：MCP2515 有 TEC/REC 寄存器；Zephyr 公共 API 不直接暴露时，在驱动里加只读接口（`can_mcp2515_get_tec_rec()`）或读寄存器快照，用于 DTC 快照，不阻塞控制环。
- Bus-Off 处理：
  1. 回调置 `bus_off_flag`；
  2. `safety` 线程 100 ms 内：电机降安全转速、置 `0xC200`、记录 TEC/REC/uptime；
  3. 调 `can_recover()`（Zephyr 有则用）；无则 `can_stop()` → 10 ms → `can_start()`；
  4. 恢复后清 flag，保持降级，等新命令。
- **注意**：TJA1050 没有复位引脚，所谓“收发器复位重同步”实际是 **MCP2515 控制器复位/重启**，不要写成收发器复位。

### 7.7 ISO-TP + UDS

- 0x7E0 请求 / 0x7E8 响应；0x7DF 功能寻址。
- BS=0、STmin=1 ms、N_Bs/N_Cr=1000 ms。
- 服务：
  - `0x10` 01/02/03；02 置 OTA pending 后复位进 Boot。
  - `0x11` 01 硬复位（可选）。
  - `0x14` 清 DTC（需解锁）。
  - `0x19` 02 按状态掩码读 DTC。
  - `0x22` F186/F187/F190/F195/F1A0 rpm/F1A1 母线/F1A2 温度/F1A3 DTC 数/F1A4 总线状态/F1A5 运行时间。
  - `0x27` 01 种子 / 02 密钥（演示级，注释写明非量产）。
  - `0x2E` 写 F1A0 目标转速覆盖、F1B0 安全转速（需解锁）。
  - `0x31` FF00 清 DTC、FF01 通信自检、FF02 擦 NVS（回 0x78）。
  - `0x3E` TesterPresent；S3=5 s。
- NRC：0x12/0x13/0x22/0x31/0x33/0x35/0x78。

### 7.8 OTA（自研 IAP，复用 `ota/core`）

**流程**

1. 上位机 → App：`0x10 02`。
2. App：写 Meta `pending=READY` → `sys_reboot()`。
3. Boot：读 Meta，进入 OTA 服务（30 s 无流量且 App 有效则回 App）。
4. 上位机：`QUERY_STATE` / `QUERY_OFFSET`。
5. 数据帧（`0xAA`，128 B）→ Boot 写 **Slot B**；每帧回 ACK/NAK（SEQ + 页数）。
6. 结束帧（LEN=0）→ CRC32 比对。
7. 通过 → `pending=INSTALLING` → 复位安装：A→Backup → 擦 A → B→A → 校验 A → `active=A, confirmed=0`。
8. 跳 App；运行 5 s 健康 → `confirmed=1`。

**异常与回滚**

| 异常 | 处理 |
|---|---|
| 传输掉电 | Meta 保留 16 KB 对齐 offset，重连续传 |
| 单帧 CRC 错 | NAK，上位机重发（≤3 次） |
| 整镜像 CRC 错 | `VERIFY_FAIL`，不擦 A，回 App |
| 安装掉电 | B 完好，Boot 重做擦/拷 |
| 新 App 3 次未确认 | Backup 覆盖 A，回滚旧版，置 `0xC500` |
| Backup 也坏 | 停 Boot，LED 快闪，等待重刷 |

**传输层**：Boot 只认 `g_Transport->read/available/write`；`Transport_CAN` 用 ISO-TP（0x7A0/0x7A8）。

### 7.9 传输抽象与接收

- `Transport` 五函数指针不变；`Transport_CAN` / `Transport_USART` 两个实例。
- CAN 接收：Zephyr CAN 驱动回调 → `k_msgq` → 协议层；ISO-TP 内部 net_buf 链，按字节消费。
- 调试 UART：`uart_rx_enable()` 异步 API = DMA + RX 超时。
- 诚实说明：Zephyr 公开 API 拿不到“DMA 剩余计数”，原 AT32 的“按剩余计数反推帧长”不能在 API 层原样复刻；需要的话另写 LL+DMA 小驱动（可选，不进主线）。

### 7.10 DTC 与快照

| DTC | 含义 | 触发 |
|---|---|---|
| `0xC100` | 总线命令超时 | 0x100 断 50 ms |
| `0xC101` | 命令帧 CRC/计数连续错 | 连续 5 帧 |
| `0xC200` | CAN Bus-Off | MCP2515 状态 = BUS_OFF |
| `0xC201` | 总线错误被动（可选） | ERROR_PASSIVE 持续 1 s |
| `0xC300/301/302/303` | 过压/欠压/过温/过流 | Sguan 状态 |
| `0xC400` | 启动失败/堵转 | 状态机 |
| `0xC500` | OTA 校验失败/回滚 | Boot |

快照：rpm、current、temp、vbus、state、TEC、REC、uptime、次数；存 NVS，`0x19` 可读，`0x14` 可清。

---

## 8. 上位机（python-can）

```powershell
python -m pip install python-can
python -c "import can; print(can.detect_available_configs())"
```

```python
bus = can.interface.Bus(interface="pcan", channel="PCAN_USBBUS1", bitrate=500000)
```

- ISO-TP 用 `isotp_lite.py` 自实现（SF/FF/CF/FC，128 B），不依赖第三方包。
- 若 `pcan` 打不开，回退 `interface="virtual"` 做无硬件自测；文档注明不冒充实机。

CLI：

```powershell
python tools/can_diag.py scan
python tools/can_diag.py dump --id 0x080 --dbc dbc/fan_node.dbc
python tools/can_diag.py uds --service 22 --did F1A0
python tools/can_ota.py trigger
python tools/can_ota.py upgrade build/f411_fan_app/zephyr/zephyr.bin --resume
python tools/can_ota.py query
python tools/can_ota.py regress
```

---

## 9. 实施计划（M0–M6）

> 执行方式：AI 连续写代码与文档，按里程碑批量编译；烧录/总线联调集中在 M1、M5、M6。改动只留工作区，**不自动 git commit**。

| 里程碑 | 内容 | 产出 | 验收 | 预估 |
|---|---|---|---|---|
| **M0 基建 + 物料确认** | 双工程骨架、overlay（分区/引脚）、构建/烧录脚本；确认 MCP2515 模块型号/晶振/电平 | 两个 elf；引脚/分区确认单 | 两个目标构建通过；Boot ≤44 KB | 1 d |
| **M1 CAN 节点** | SPI3 + MCP2515 驱动、500 kbps、INT 接收、16 组滤波；PCAN 双向收发 | `can_node` 配置、`can_smoke` | PCAN 发 0x100 能收、回 0x080；1000 帧 0 丢失 | 1.5 d |
| **M2 信号层** | DBC、0x080 10 ms、0x100 解析、0x180 事件、counter+CRC8、超时降级、DTC/NVS | `fan_node.dbc`、`can_signal.c`、`safety.c` | 抖动 <1 ms；负载 <5%；断 0x100 50 ms 降级 + DTC | 1 d |
| **M3 诊断** | ISO-TP、UDS、NRC、S3/P2、TEC/REC、Bus-Off 恢复 | `uds_server.c`、`can_diag.py` | 全服务通过；Bus-Off 恢复 <200 ms | 1.5 d |
| **M4 电机** | SguanESC 移植、TIM1 六路互补+死区、ADC 注入、20 kHz 环、1 kHz 低速环 | `bldc_pwm.c`、`bldc_adc.c`、`esc_port.c` | 六路时序/死区正确；ISR <25 µs；电机可转（若有功率级） | 2 d |
| **M5 OTA** | Boot 决策/安装/回滚、Meta、`Transport_CAN`、`0xAA` 协议、CAN 升级、续传 | `boot/*`、`ota_meta.c` | 100 KB 升级成功；50% 断电续传；坏镜像/未确认回滚 | 2 d |
| **M6 工具与验收** | `can_ota.py`、`regress.py`、README、踩坑记录、证据归档 | 工具 + 文档 | 一条命令跑完验收 | 1 d |
| 缓冲 | 硬件电平/晶振差异、PCAN 驱动 | — | — | 1 d |

**关键路径**：M0 → M1 → M2 → M3 → M5 → M4 → M6。
**建议**：先跑通 CAN + OTA，再上电机功率级；M0 必须确认 MCP2515 模块的晶振频率与电平，否则 M1 会卡在 SPI 读不出 CANSTAT。

---

## 10. 闭环验证方案（OpenOCD + PCAN）

```
PC ──USB── PCAN-USB ──CAN_H/CAN_L(60Ω)── TJA1050 ── MCP2515 ──SPI3── F411
PC ──USB── DAPLink ──SWD── F411（烧录/调试）
              └──── CDC TX/RX ── PB7/PB6（日志，115200）
```

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

west build -b blackpill_f411ce applications/stm32f4/f411_fan_node/boot -d build/f411_fan_boot --pristine
west build -b blackpill_f411ce applications/stm32f4/f411_fan_node/app  -d build/f411_fan_app  --pristine

openocd -f interface/cmsis-dap.cfg -f target/stm32f4x.cfg `
  -c "program build/f411_fan_boot/zephyr/zephyr.elf verify reset exit"
openocd -f interface/cmsis-dap.cfg -f target/stm32f4x.cfg `
  -c "program build/f411_fan_app/zephyr/zephyr.elf verify reset exit"
```

测试用例：

| # | 用例 | 方法 | 判据 |
|---|---|---|---|
| T1 | 构建/烧录 | 双镜像 + openocd | 复位 1 s 内串口心跳 |
| T2 | SPI/MCP2515 自检 | 读 CANSTAT/CNF，回环模式 | 寄存器读写正确；回环收发一致 |
| T3 | 500k 周期帧 | PCAN + `can_diag scan` | 0x080 每 10 ms，抖动 <1 ms，负载 <5% |
| T4 | 命令响应 | 发 0x100 改目标 | 0x080 状态 5 ms 内变化 |
| T5 | CRC/counter | 注入坏 CRC8 | 丢帧计数 +5 后 DTC 0xC101 |
| T6 | 命令超时 | 停发 0x100 | 50 ms 内安全转速 + DTC 0xC100；重新使能才恢复 |
| T7 | Bus-Off | 短接 CANH/CANL 或拔终端 | 状态 BUS_OFF → DTC 0xC200 + 安全转速；恢复 <200 ms |
| T8 | TEC/REC 快照 | 注入错误帧 | 快照可读，计数递增 |
| T9 | UDS 全服务 | `can_diag uds` | 0x10/0x22/0x27/0x2E/0x31/0x3E 全通过 |
| T10 | NRC | 非法长度/会话/密钥 | 0x13/0x22/0x33/0x35 |
| T11 | DTC + 快照 | 触发超时 → 断电 → 上电 | 0x19 可读，快照完整 |
| T12 | PWM 时序 | 逻辑分析仪 6 路 | 互补正确、死区 ≈1 µs、force-low 全低 |
| T13 | 控制环预算 | DWT 计数 | ISR <25 µs |
| T14 | CAN OTA | 100 KB 镜像 | 成功、CRC 一致、<25 s（500k 单帧有效载荷 7 B 估算） |
| T15 | 续传 | 50% 拔电重启 | 从 16 KB 页续传成功 |
| T16 | 回滚 | 坏镜像 / 新 App 3 次未确认 | 自动回 Backup，节点恢复 0x080 |
| T17 | 回归 | USART 日志 + SWD | 不抢占、不死机 |

`tools/regress.py` 按 T3–T11、T14–T16 顺序跑，输出 PASS/FAIL + 日志；硬件未接只跑 T1/T12/T13。

---

## 11. 风险与缓解

| 风险 | 触发 | 缓解 |
|---|---|---|
| 误把 TJA1050 当控制器 | 直接把 UART 接 TXD/RXD | 本方案已纠正；必须加 MCP2515 |
| MCP2515 模块电平不匹配 | 5 V RXD 直连 3.3 V | 用带电平转换的模块；或 MCP2515 3.3 V + RXD 分压 |
| 晶振不是 8 MHz | DT 写错 `clock-frequency` | M0 看模块丝印/晶振；用 `can_calc_timing` 自动算 |
| SPI 读不到 CANSTAT | 接线/CS/INT 错 | T2 回环自检；示波器看 SCK/MOSI |
| 96 MHz 下 40 kHz 超时 | ISR >50 µs | 默认 20 kHz；DWT 实测后再评估 |
| Boot 超 48 KB | 链接溢出 | M0 体积闸门；`-Os`、关日志、裁 ISO-TP 缓冲；仍超改裸机 Boot |
| 续传粒度误解 | 掉电从 1 KB 继续 | 明确 16 KB 页回退；上位机显示页号 |
| PCAN/python-can 环境 | `pcan` 打不开 | `detect_available_configs`；virtual 自测；驱动重装 |
| 中断里打日志 | 控制环抖动 | 代码评审 + `CONFIG_LOG_MODE_DEFERRED`；ISR 只置标志 |
| 电机功率级未定 | M4 无法实转 | 先逻辑分析仪验收 PWM/ADC；参数按铭牌填 `UserData_Motor.h` |

---

## 12. 验收清单

1. Boot + App 双镜像构建通过，OpenOCD 烧录后 1 s 内串口心跳。
2. SPI3 + MCP2515 寄存器自检 + 回环通过；PCAN 500 kbps 双向 1000 帧 0 丢失。
3. PCAN 收到 0x080 每 10 ms（抖动 <1 ms），负载 <5%。
4. 0x100 命令 → 0x080 状态 5 ms 内变化；counter/CRC8 错误可计数。
5. 命令超时 50 ms → 安全转速 + DTC `0xC100`，需重新使能恢复。
6. Bus-Off → `0xC200` + 安全转速；`can_recover` 后 <200 ms 恢复；TEC/REC 快照可读。
7. UDS 0x10/0x22/0x27/0x2E/0x31/0x3E 全通过，四个 NRC 正确。
8. DTC 0x19/0x14 + 快照掉电保持。
9. 六路 PWM 互补 + 死区 ≈1 µs，force-low 全低，无直通。
10. 20 kHz ISR <25 µs（DWT），ADC 4 通道与 PWM 同步。
11. CAN OTA 100 KB 成功，CRC 一致，耗时达标。
12. 50% 断电从 16 KB 页续传成功；坏镜像不擦 A；新 App 3 次未确认自动回滚。
13. USART 日志、SWD 调试、电机运行不互相阻塞。

---

## 13. 决策记录与待确认

### 已确认

| 编号 | 决策 | 结果 |
|---|---|---|
| D1 | CAN 硬件 | **TJA1050 收发器 + 外挂 MCP2515 控制器（SPI3）**；TJA1050 只做 PHY |
| D2 | 板子 | **WeAct Blackpill F411CE**（96 MHz / 512 KB / 128 KB） |
| D3 | 调试日志 | **USART1 重映射 PB6/PB7**，PA9/PA10 全给 TIM1 |
| D4 | OTA | **自研 IAP：48 KB Boot + A/B 2×128 KB + Backup 128 KB**，复用 `0xAA` 协议 |

### 待确认（M0 前）

| 编号 | 问题 | 影响 | 建议 |
|---|---|---|---|
| **D5** | 你手上的 TJA1050 板上是否还有一颗 **MCP2515（18 脚）**？ | 有 → 直接当 SPI 模块用；没有 → 需补一块 MCP2515 模块 | 看板子丝印；拍照/型号发我 |
| **D6** | MCP2515 模块的晶振（8 MHz / 16 MHz）与供电（5 V / 3.3 V） | 决定 DT `clock-frequency` 与电平方案 | M0 目视 + 万用表 |
| **D7** | 是否有电机功率级/栅极驱动板、电机极对数/母线电压 | 决定 M4 能否实转与参数 | 有则按铭牌填；无则先做 PWM/ADC 验收 |

---

## 14. 命令与路径速查

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

west build -b blackpill_f411ce applications/stm32f4/f411_fan_node/boot -d build/f411_fan_boot --pristine
west build -b blackpill_f411ce applications/stm32f4/f411_fan_node/app  -d build/f411_fan_app  --pristine

arm-none-eabi-size build/f411_fan_boot/zephyr/zephyr.elf
arm-none-eabi-size build/f411_fan_app/zephyr/zephyr.elf

openocd -f interface/cmsis-dap.cfg -f target/stm32f4x.cfg -c "program build/f411_fan_boot/zephyr/zephyr.elf verify reset exit"
openocd -f interface/cmsis-dap.cfg -f target/stm32f4x.cfg -c "program build/f411_fan_app/zephyr/zephyr.elf verify reset exit"

python -m serial.tools.miniterm COM10 115200
python -m pip install python-can
python tools/can_diag.py scan
python tools/can_ota.py upgrade build/f411_fan_app/zephyr/zephyr.bin --resume
```

关键参考：

- `zephyr/drivers/can/can_mcp2515.c`、`zephyr/dts/bindings/can/microchip,mcp2515.yaml`
- `zephyr/subsys/canbus/isotp`、`zephyr/samples/subsys/canbus/isotp`
- `zephyr/boards/weact/blackpill_f411ce/blackpill_f411ce.dts`
- `AT32F421G8U7_WorkBench/ota/core/*`、`tools/iap_host_tool/*`
- `AT32F421G8U7_WorkBench/docs/CAN功能补齐-可执行计划.md`

---

## 15. 诚实边界（写进 README）

- 只做 Classic CAN 2.0B，不做 CAN FD。
- **TJA1050 只是收发器**；没有 MCP2515 就没有 CAN 节点，不能把 UART 直连 TXD/RXD。
- TEC/REC 精确计数来自 MCP2515 寄存器；Zephyr 公共 API 不直接暴露时，用驱动扩展接口读取，不谎称“标准 API 自带”。
- Bus-Off 恢复是 **MCP2515 控制器复位/重启**，不是 TJA1050 收发器复位。
- UDS 安全访问是演示级 seed/key，不声称通过 ISO 14229 一致性测试。
- 未接真实整车，网络是“1 节点 + 1 个 PCAN”。
- E2E 是 counter + CRC8 简化版，不等价 AUTOSAR E2E Profile。
- “零拷贝”指 CAN 驱动 net_buf 到协议层；UART 侧是异步 DMA 缓冲，不逐字节中断。
- 回滚依赖 Backup 槽；Backup 也坏时只能停在 Boot，不承诺“永不砖”。
- F411 是 96 MHz，不是 120 MHz；控制环按 20 kHz 设计。

---

## 附录 A：如果不加 MCP2515 的替代路径

| 路径 | 可行性 | 说明 |
|---|---|---|
| 换成“内含 MCU + CAN 控制器 + TJA1050”的 **UART-CAN 桥模块** | 可行，但能力受限 | 模块自己管 ID/过滤/Bus-Off；固件只能透传。ISO-TP/UDS 取决于模块是否允许自定义 ID；多数廉价模块只做固定 ID 透传 |
| **软件模拟 CAN（bit-bang）** | **不可行** | 500 kbps 位宽 2 µs，要处理仲裁/位填充/CRC/ACK；与 20 kHz 电机环共用 CPU，F411 96 MHz 下不现实，且 Zephyr 无现成驱动 |
| 只做 UART 调试、不做 CAN | 可行但偏离目标 | 项目退化为“BLDC + OTA over UART”，简历里的 CAN/UDS/总线降级全部删除 |

**结论**：TJA1050 已经在手上，补一颗 MCP2515 是唯一既保留全部技术点、成本又最低的路径。

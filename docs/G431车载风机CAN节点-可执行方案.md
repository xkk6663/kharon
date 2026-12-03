# CT117E-M4（STM32G431RB）车载风机 CAN 节点方案

> 版本 v1.2（2026-12-03，范围按方案 C 收缩）
> 板卡：**CT117E-M4 V1.2（4T Tech）**，STM32G431RBT6，128 KB Flash / 32 KB SRAM / 170 MHz
> 原理图：`H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf`（V1.1 兼容）
> 基线：`C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace`（Zephyr 4.5.99 / west 1.5.0）
> 本期范围：**CT117E 只做 CAN 节点 + UDS + CAN OTA**；电机功率级不接实机，作为后续扩展。
> 验收与简历输出见：`docs\CT117E-CAN节点-验收与简历方案.md`
> **实施入口已更新**：以 `docs\CT117E-CAN节点-源码调研与实施计划.md` 为准；应用目录为 `applications/stm32g4/ct117e_can_node`，本文旧文中的 `ct117e_fan_node` 尚未创建。

---

## 0. 一页结论

| 项 | 结论 |
|---|---|
| 板卡 | CT117E-M4 V1.2（4T Tech），G431RBT6，**24 MHz HSE**，板载 DAP Link（GD32F350） |
| CAN | **FDCAN1：PA11(RX) / PA12(TX)**，接 TJA1050 5 V；这是唯一引出的 FDCAN 引脚 |
| TJA1050 供电 | J3-3 **VBUS 5 V**，J3-2 GND；CANH/CANL 到 PCAN |
| 调试日志 | **USART1 PA9/PA10**（板载 DAP Link 的 UART），不是 PB6/PB7 |
| 电机 | **本期不接实机（方案 C）**：CT117E 只做 CAN/UDS/OTA 节点；电机功率级与驱动留作后续扩展，不作为本期验收项 |
| ADC | PA1–PA7（J3），但板上 AO/POT 网络共用，需按原理图断开跳线/0R |
| Flash | Boot 20 KB + Meta 4 KB + NVS 4 KB + A/B 2×50 KB；续传 **2 KB** |
| Boot | 裸机 20 KB（FDCAN + ISO-TP + `0xAA` + Flash + Meta） |
| 实测 | Zephyr 最小固件 **FLASH 17,564 B / RAM 4,480 B** |
| 最大限制 | **PA8/9/10 = LCD_RD/USART1；PB12–15 = SPI2 NOR Flash；无法在扩展口直接做六路互补 PWM** |

### 0.1 原理图确认的引脚事实

| 引脚 | 板上连接 | 能否直接用 |
|---|---|---|
| PA0 | 按键 B4 | 否（未引出） |
| PA1–PA7 | J3 的 EXT_1–EXT_7；同时接板上 AO/POT 网络 | 可用作 ADC，但要断开板上模拟网络 |
| PA8 | LCD_RD（CN3） | 否（LCD 控制） |
| PA9 / PA10 | USART1_TX / RX，接板载 DAP Link UART | **可作调试日志** |
| PA11 / PA12 | USB_DM / USB_DP；J1-1/2；也是 FDCAN1_RX/TX | **可作 CAN**，但 USB Device 让位 |
| PA13 / PA14 | SWDIO / SWCLK，接 DAP Link | 调试 |
| PB0–PB2 | 按键 B1–B3 | 否（未引出） |
| PB6 / PB7 | I2C_SCL / SDA（EEPROM、MCP4017） | 否（未引出） |
| PB10 / PB11 | J1-3/4，未占用 | 可作 EN1/EN2 |
| PB12 | J1-5；SPI2 片选（NOR Flash） | 可作 EN3，需断开 NOR Flash 的 0R/跳线 |
| PB13 / PB14 / PB15 | J1-6/7/8；SPI2 SCK/MISO/MOSI（NOR Flash），也是 TIM1_CH1N/2N/3N | 可作 3 路 PWM，需断开 NOR Flash |
| PC0–PC15 | LCD 数据总线 | 否 |

### 0.2 能力边界

- **板上没有三相逆变器、没有栅极驱动、没有相电流采样**；电机功率级必须外接。
- **扩展口给不出六路互补 PWM**：PA8/9/10 被 LCD_RD/USART1 占用，PB13/14/15 只有低侧互补通道（CH1N/2N/3N），且与 NOR Flash 共用。
- 因此本项目在 CT117E 上有两条路：
  1. **外接 3 输入 + 3 EN 驱动器**（推荐，免焊 MCU）：PB13/14/15 出 3 路 PWM，PB10/11/12 出 3 路 EN，实现六步换相的“高侧 PWM、低侧常通、浮空相 EN=0”。
  2. **焊 PA8/9/10 做六路互补 PWM**（不推荐）：要放弃 LCD 和 USART1 调试，且 PB12–15 仍要让给 NOR Flash。
- 若你已有“六输入”功率级（高侧/低侧各 3 路），必须走第 2 条，或换一块带逆变器的 G431 板。
- 128 KB 没有第三块 Backup：A/B 双槽 + 旧槽保留；两个槽都坏只能停 Boot。

---

## 1. 调研与实测

### 1.1 板卡资源

| 项 | 值 |
|---|---|
| MCU | STM32G431RBT6，Cortex-M4F，170 MHz，128 KB Flash / 32 KB SRAM，1× FDCAN |
| HSE | **24 MHz**（X1，原理图确认） |
| 板载调试 | DAP Link（GD32F350），SWD + USART1 透传 |
| 板载外设 | LCD（PC0–PC15 + PA8）、按键（PA0/PB0–PB2）、EEPROM（I2C）、NOR Flash（SPI2）、MCP4017、TLC555、运放 |
| 扩展口 | J3：PA1–PA7；J1：PA11/PA12 + PB10–PB15；J2：电源 |

### 1.2 Zephyr 支持

| 项 | 状态 |
|---|---|
| 板级 | 用 `nucleo_g431rb` + overlay（CT117E 无专用 Zephyr 板级；时钟 24 MHz 与 Nucleo 一致） |
| CAN 驱动 | `can_stm32_fdcan.c`；`CONFIG_CAN_STM32_FDCAN` |
| DT 绑定 | `st,stm32-fdcan`；引脚 `fdcan1_rx_pa11` / `fdcan1_tx_pa12` 已确认存在 |
| ISO-TP | `zephyr/subsys/canbus/isotp`；`CONFIG_ISOTP` |
| 依赖修复 | `hal_stm32` sparse-checkout 补 `stm32cube/stm32g4xx`（两个 x）；全局 git 代理 `127.0.0.1:7890` 失效，拉取时用 `-c http.proxy=` |

### 1.3 基线体积（实测）

```
FLASH: 17,564 B / 128 KB (13.40%)
RAM:    4,480 B /  32 KB (13.67%)
text 17,448 / data 116 / bss 4,315
```

### 1.4 时钟

24 MHz HSE：PLL M=6，N=85，P=2，Q=4 → VCO 340 MHz → SYSCLK 170 MHz，FDCAN 时钟 85 MHz。500 kbps 由 `can_calc_timing()` 计算，采样点 87.5%。

---

## 2. 目标与范围

### 2.1 要做

- **CAN 节点**：FDCAN1 + TJA1050，500 kbps，中断接收，0x080/0x100/0x180，DBC、counter+CRC8。
- **UDS**：ISO-TP + 0x10/0x14/0x19/0x22/0x27/0x2E/0x31/0x3E。
- **OTA**：裸机 Boot 20 KB + A/B 2×50 KB，2 KB 续传、CRC32、ACK/NAK、回滚。
- **电机**：外接 3 输入 + 3 EN 驱动器，PB13/14/15 PWM + PB10/11/12 EN，20 kHz 六步换相；SguanESC 的 PLL/PID 核心复用，换相输出层改写。
- **调试**：USART1 PA9/PA10（板载 DAP Link），SWD。
- **ADC**：PA1–PA7 做 Ua/Ub/Uc/VBUS/Ibus，断开板上 AO/POT 网络。

### 2.2 不做 / 降级

- 不在 CT117E 上焊 PA8/9/10 做六路互补 PWM（除非你明确选择“6-PWM 焊线版”）。
- 不使用 LCD、按键、EEPROM、NOR Flash（引脚让给电机/CAN）。
- 不做 CAN FD。
- UDS 安全访问为演示级 seed/key。
- 不接真实整车，只做 1 节点 + 1 个 PCAN。

---

## 3. 系统架构

```
PC ──USB── PCAN ──CAN_H/CAN_L── TJA1050 ──PA11/PA12── G431
PC ──USB── 板载 DAP Link ──SWD── G431；UART ──PA9/PA10（日志）
                                 │
                                 ├─ PB13/14/15 (TIM1 CH1N/2N/3N) → 外部驱动器 IN1/2/3
                                 ├─ PB10/11/12 (GPIO)             → 外部驱动器 EN1/2/3
                                 └─ PA1–PA7 (ADC)                 → 相电压/母线/电流
```

```
应用/业务   can_signal(DBC)  safety  dtc_store  uds_server  ota_app_hook
服务        isotp(Zephyr) ←→ Zephyr CAN API (can_stm32_fdcan)
驱动        usart1(PA9/10)  bldc_pwm(TIM1 CH1N/2N/3N + GPIO EN)  bldc_adc(ADC1)  fdcan1
内核        Zephyr kernel / NVS / flash_area
```

### 3.1 线程预算

| 执行体 | 频率 | 预算 |
|---|---|---|
| TIM1_UP ISR | 20 kHz | ≤20 µs |
| can_rx | 事件 | ≤200 µs/帧 |
| uds_server | 事件 | ≤5 ms/请求 |
| can_tx | 10 ms | ≤1 ms |
| safety | 100 ms | ≤2 ms |

---

## 4. 硬件设计

### 4.1 引脚表（最终）

| 功能 | 引脚 | 扩展口 | 说明 |
|---|---|---|---|
| FDCAN1_RX | **PA11** | J1-1 | TJA1050 RXD → PA11 |
| FDCAN1_TX | **PA12** | J1-2 | PA12 → TJA1050 TXD |
| USART1_TX | PA9 | 板载 DAP Link | 日志 115200 |
| USART1_RX | PA10 | 板载 DAP Link | 日志 |
| PWM IN1 | **PB13** | J1-6 | TIM1_CH1N |
| PWM IN2 | **PB14** | J1-7 | TIM1_CH2N |
| PWM IN3 | **PB15** | J1-8 | TIM1_CH3N |
| EN1 | **PB10** | J1-3 | GPIO，浮空相 EN=0 |
| EN2 | **PB11** | J1-4 | GPIO |
| EN3 | **PB12** | J1-5 | GPIO；与 NOR Flash CS 共用，需断开 0R |
| ADC Ua | PA1 | J3-4 | 相电压 A |
| ADC Ub | PA2 | J3-5 | 相电压 B |
| ADC Uc | PA3 | J3-6 | 相电压 C |
| ADC VBUS | PA4 | J3-7 | 母线电压 |
| ADC Ibus | PA5 | J3-8 | 电流采样 |
| 备用 | PA6 / PA7 | J3-9/10 | 温度/备份 |
| SWDIO / SWCLK | PA13 / PA14 | 板载 DAP Link | 调试 |
| LED | PC13 | 板上 | 状态 |
| 5 V | VBUS | J3-3 | TJA1050 VCC |
| GND | GND | J3-2 | 共地 |

**不能用的引脚**：PA0（按键 B4）、PA8（LCD_RD）、PB0–PB2（按键）、PB6/PB7（I2C）、PC0–PC15（LCD）。

### 4.2 TJA1050 接线

```
G431 PA12（FDCAN1_TX，J1-2） ──→ TJA1050 TXD (pin 1)
G431 PA11（FDCAN1_RX，J1-1） ←── TJA1050 RXD (pin 4)
J3-3 VBUS 5 V ───────────────→ TJA1050 VCC
J3-2 GND ────────────────────→ TJA1050 GND
TJA1050 S ── GND（正常高速模式）
TJA1050 CANH / CANL ── 双绞 ──→ PCAN
```

- **为什么是 PA11/PA12**：G431 的 FDCAN1 只有两组引脚：PA11/PA12 或 PB8/PB9；CT117E 只引出 PA11/PA12，PB8/PB9 不在 J1/J3。
- PA11/PA12 同时是 USB_DM/DP；用 CAN 后 **G431 的 USB Device 不可用**，但板载 DAP Link 的 USB 仍可用于 SWD/串口。
- TJA1050 是 5 V 器件；PA11/PA12 按 G431 数据手册为 FT（5 V 容忍），但 M0 仍要用引脚表/万用表复核。若实测不是 FT，RXD 加 10 k/20 k 分压，或换 SN65HVD230。
- 终端电阻：TJA1050 模块 120 Ω + PCAN 120 Ω = 60 Ω，不要并第三个。

### 4.3 电机功率级（板上没有，必须外接）

**推荐方案 A：3 输入 + 3 EN 驱动器（免焊 MCU）**

| 驱动器信号 | 接到 | 作用 |
|---|---|---|
| IN1 / IN2 / IN3 | PB13 / PB14 / PB15 | 3 路 PWM（TIM1 CH1N/2N/3N） |
| EN1 / EN2 / EN3 | PB10 / PB11 / PB12 | 独立使能；EN=0 时该半桥浮空 |
| VM | 24 V 母线 | 电机电源 |
| GND | 共地 | — |
| 相输出 | 电机 U/V/W | — |

- 推荐 DRV8313（3 输入、3 独立 EN、内部死区/电荷泵，适合小功率风机）；更大电流选 DRV8332 或外置栅极驱动。
- 六步换相：每一步“一相高侧 PWM、一相低侧常通、一相 EN=0 浮空”。
- 3 输入驱动器内部带死区；MCU 侧只需在换相时做 1 µs 软件死区（先关 EN，再改 IN）。
- **PB12–PB15 与板上 NOR Flash 的 SPI2 共用**：用前拆掉 R42/R43 等 0R 或配置跳线，断开 U9，避免总线冲突。
- **PA1–PA7 与板上 AO/POT 网络共用**：用前按原理图断开 J9/J10/J12/J14/J16/J19/J20 等跳线，避免运放/电位器加载。

**方案 B：六路互补 PWM（需要焊 MCU 引脚）**

- 焊 PA8/9/10（LQFP64 pin 42/43/44）+ PB13/14/15（pin 35/36/37），做 6 路互补。
- 代价：PA8 是 LCD_RD，PA9/PA10 是 USART1；要放弃 LCD 和原调试串口。调试改 **USART2 PA2/PA3**（J3 引出），ADC 改 PA1/PA4–PA7。
- 只有在你有“六输入”功率级（高侧/低侧各 3 路）时才值得这样做。

**方案 C：分离式 ESC**

- CT117E 只做 CAN/UDS/OTA 节点；电机由另一块带逆变器的 G431 板（或现成 ESC）驱动，两者用 CAN 通信。
- 优点：不动 CT117E；缺点：两块板。

### 4.4 与 F411 方案的差异

| 项 | F411CE + MCP2515 | CT117E G431 |
|---|---|---|
| CAN | SPI MCP2515 | **FDCAN1 PA11/PA12** |
| 调试 | PB6/PB7 | **PA9/PA10（板载 DAP Link）** |
| PWM | PA8/9/10 + PB13/14/15 六路 | **PB13/14/15 三路 + PB10/11/12 EN**（或焊 PA8/9/10 做六路） |
| Flash | 512 KB | **128 KB** |
| OTA | 48K Boot + 128K A/B + Backup | **20K Boot + 50K A/B，无 Backup** |
| 电机功率级 | 外部 | **板上没有，必须外接** |

---

## 5. Flash / RAM 分区

| 区域 | 起始 | 结束 | 大小 | 页数（2 KB） |
|---|---|---|---|---|
| Boot | `0x08000000` | `0x08004FFF` | 20 KB | 10 |
| Meta | `0x08005000` | `0x08005FFF` | 4 KB | 2 |
| NVS | `0x08006000` | `0x08006FFF` | 4 KB | 2 |
| Slot A | `0x08007000` | `0x080137FF` | 50 KB | 25 |
| Slot B | `0x08013800` | `0x0801FFFF` | 50 KB | 25 |

- App 链接 `slot_a_partition`（`0x08007000`）。
- 续传页 2 KB；掉电回退到页起点。
- 无第三 Backup：下载写非活动槽，旧槽保留；切换只改 Meta。
- 若 App >50 KB：NVS 压到 2 KB、Boot 压到 18 KB，可给 A/B 各 51 KB；M0 做体积闸门。

### 5.1 Meta / DTC

```c
typedef struct {
    uint32_t magic;        /* 'K','H','A','O' */
    uint16_t seq;
    uint8_t  active_slot;  /* 0=A, 1=B */
    uint8_t  pending;
    uint32_t offset;       /* 2 KB 对齐 */
    uint32_t image_len;
    uint32_t image_crc32;
    uint8_t  confirmed;
    uint8_t  boot_count;
    uint16_t reserved;
    uint32_t crc32;
} ota_meta_t;
```

DTC 表沿用：0xC100 命令超时、0xC101 CRC/计数错、0xC200 Bus-Off、0xC201 错误被动、0xC300–303 过压/欠压/过温/过流、0xC400 启动失败、0xC500 OTA 回滚。

### 5.2 RAM 预算（32 KB）

| 用途 | 预算 |
|---|---|
| Zephyr 内核 + 驱动 + 栈 | ~12 KB |
| FDCAN + ISO-TP（4×128 B） | ~4 KB |
| UDS | ~1 KB |
| 电机结构 + 浮点 | ~2 KB |
| NVS/日志 | ~3 KB |
| 余量 | ≥8 KB |

---

## 6. 模块与目录

```
applications/stm32g4/ct117e_fan_node/
├── app/            # Zephyr App
│   ├── boards/nucleo_g431rb.overlay
│   └── src/{main,can_signal,safety,dtc_store,uds_server,ota_app_hook}.c
│       └── motor/{esc_port,bldc_pwm,bldc_adc}.c + SguanESC/
├── boot/           # 裸机 Boot
│   └── src/{main,install,fdcan,isotp,flash}.c
├── common/ota_core/  # 从 AT32 拷贝
├── dbc/fan_node.dbc
└── tools/{can_diag.py,can_ota.py,isotp_lite.py,regress.py}
```

| 模块 | 说明 |
|---|---|
| `bldc_pwm` | TIM1 CH1N/2N/3N 三路 PWM + PB10/11/12 EN；六步换相表 |
| `bldc_adc` | ADC1 注入 PA1–PA5；断开板上 AO/POT |
| `fdcan_port` | FDCAN1 初始化、TEC/REC 读取（ECR） |
| `boot` | 裸机 FDCAN + ISO-TP + `0xAA` + Flash + Meta |

---

## 7. 关键设计

### 7.1 三路 PWM + 三路 EN（六步换相）

- TIM1 中心对齐 20 kHz；只用 CH1N/CH2N/CH3N（PB13/14/15）。
- CH1/2/3 引脚（PA8/9/10）不配置 AF，保持 LCD/USART1；只开 `CC1NE/CC2NE/CC3NE`，`CC1E/CC2E/CC3E=0`。
- CH1N 是 CH1 的互补：若希望高侧占空比 D，写 `CCR = (1-D) × ARR`（按极性再校正）。
- PB10/11/12 为 GPIO EN；EN=0 时驱动器该相半桥浮空。
- 换相顺序（示例）：
  1. 关当前 EN → 1 µs 死区；
  2. 改 IN 占空比/电平；
  3. 开目标 EN。
- 六步表（高侧 PWM / 低侧常通 / 浮空）：

| Step | 高侧 PWM | 低侧 ON | 浮空 |
|---|---|---|---|
| 1 | A | B | C |
| 2 | A | C | B |
| 3 | B | C | A |
| 4 | B | A | C |
| 5 | C | A | B |
| 6 | C | B | A |

- 3 输入驱动器（DRV8313）内部有死区和电荷泵，不依赖 bootstrap；这是它比“3 高侧 PWM + 3 低侧 GPIO 驱动六输入 stage”更稳的原因。
- 若你已有六输入 stage，走方案 B 焊 PA8/9/10，按原 SguanESC 六路互补实现。

### 7.2 控制环

- 20 kHz：ADC 注入 → `SguanESC_High_Loop()` → 换相输出层。
- 1 kHz：`SguanESC_Low_Loop()`。
- ISR 只读写固定结构；日志/CAN/UDS 在线程。
- DWT 实测目标 <20 µs。

### 7.3 FDCAN 配置

```dts
&fdcan1 {
    status = "okay";
    pinctrl-0 = <&fdcan1_rx_pa11 &fdcan1_tx_pa12>;
    pinctrl-names = "default";
    bus-speed = <500000>;
    sample-point = <875>;
};
```

- `CONFIG_CAN=y`、`CONFIG_CAN_STM32_FDCAN=y`、`CONFIG_ISOTP=y`。
- 24 MHz HSE → PLL Q=4 → 85 MHz FDCAN 时钟；`clk-divider` 默认 1。
- 滤波：0x100、0x7E0、0x7DF；0x080/0x180 只发。
- 只发 Classic 帧，不置 FDF/BRS。

### 7.4 报文 / UDS / OTA

- 报文：0x080（10 ms）、0x100（命令）、0x180（故障）；UDS 0x7E0/0x7E8/0x7DF；OTA 0x7A0/0x7A8。
- UDS 服务与 NRC 同 F411 版。
- OTA：0x10 02 → Meta READY → Boot；写非活动槽；CRC32；切 active；新 App 5 s 确认；3 次失败切回旧槽；2 KB 续传。
- Boot 只做 FDCAN + ISO-TP + `0xAA` + Flash + Meta，不跑电机/UDS。

### 7.5 Bus-Off

- `can_get_state()` 拿 ERROR_ACTIVE/PASSIVE/BUS_OFF；TEC/REC 读 FDCAN ECR。
- Bus-Off → 安全转速 + DTC 0xC200；`can_recover()` 或 stop/start；恢复 <200 ms。
- TJA1050 无复位脚，恢复的是 FDCAN 控制器。

---

## 8. 上位机

同 F411 版：python-can + PCAN 500k；`isotp_lite.py`；`can_diag.py` / `can_ota.py`。

```powershell
python -m pip install python-can
python tools/can_diag.py scan
python tools/can_ota.py upgrade build/ct117e_fan_app/zephyr/zephyr.bin --resume
```

---

## 9. 实施计划

| 里程碑 | 内容 | 验收 | 预估 |
|---|---|---|---|
| M0 | overlay/分区/Boot 框架；拆 NOR Flash 0R、断 AO/POT 跳线；确认 PA11/PA12 5 V 容忍；体积闸门 | Boot ≤20 KB；App ≤50 KB | 1.5 d |
| M1 | FDCAN1 PA11/PA12 + TJA1050，500 kbps，PCAN 双向，loopback | 1000 帧 0 丢失 | 1.5 d |
| M2 | DBC/0x080/0x100/0x180、counter+CRC8、超时降级、DTC | 抖动 <1 ms；断帧 50 ms 降级 | 1 d |
| M3 | ISO-TP/UDS/NRC/Bus-Off/TEC-REC | 全服务通过；Bus-Off 恢复 <200 ms | 1.5 d |
| M4 | 外接 3 输入驱动器；PB13/14/15 PWM + PB10/11/12 EN；ADC PA1–PA5；SguanESC 适配 | 六步波形/死区正确；电机可转 | 2.5 d |
| M5 | 裸机 Boot + A/B + 2 KB 续传 + 回滚 | 100 KB 升级；断电续传；回滚 | 2 d |
| M6 | 工具/回归/README/证据 | 一条命令跑完 | 1 d |

---

## 10. 闭环验证

```
PC ── PCAN ── TJA1050 ── PA11/PA12 ── G431
PC ── 板载 DAP Link ── SWD + USART1(PA9/PA10)
```

测试：T1 构建/烧录；T2 FDCAN loopback；T3 0x080 10 ms；T4 命令响应；T5 CRC；T6 超时降级；T7 Bus-Off；T8 TEC/REC；T9 UDS；T10 NRC；T11 DTC 掉电；T12 三路 PWM + 三 EN 波形/死区；T13 ISR <20 µs；T14 CAN OTA；T15 2 KB 续传；T16 回滚；T17 日志/SWD 不阻塞。

---

## 11. 风险

| 风险 | 缓解 |
|---|---|
| 板上没有逆变器 | 外接 3 输入 + 3 EN 驱动器（方案 A），或换 ESC 板（方案 C） |
| 扩展口无六路 PWM | 方案 A 用 3 PWM + 3 EN；方案 B 焊 PA8/9/10 |
| PB12–15 与 NOR Flash 共用 | 拆 R42/R43 0R/跳线，确认 U9 不选中 |
| PA1–PA7 与 AO/POT 共用 | 断 J9/J10/J12/J14/J16 等跳线，万用表确认阻抗 |
| PA11/PA12 不是 FT | RXD 分压/SN65HVD230 |
| PA11/PA12 占 USB | 接受；DAP Link USB 仍可调试 |
| Boot/App 超体积 | 砍日志/shell/ISO-TP 缓冲；NVS 2 KB 换 51 KB 槽 |
| HSE 24 MHz 固定 | PLL M=6/N=85/P=2/Q=4；不要套用 8 MHz 参数 |

---

## 12. 验收

1. Boot/App 构建通过，Boot ≤20 KB、App ≤50 KB；OpenOCD 烧录后 1 s 心跳。
2. PCAN 500 kbps 双向 1000 帧 0 丢失；0x080 10 ms 抖动 <1 ms。
3. 0x100 命令 5 ms 内响应；CRC/计数错误可计数。
4. 超时 50 ms → 安全转速 + 0xC100；Bus-Off → 0xC200 + 恢复 <200 ms。
5. UDS 全服务 + 4 个 NRC 正确；DTC/快照掉电保持。
6. 三路 PWM + 三 EN 波形正确，死区 ≈1 µs，浮空相 EN=0。
7. 20 kHz ISR <20 µs；ADC 4 通道与 PWM 同步。
8. 100 KB OTA 成功；2 KB 续传；坏镜像/未确认回滚。
9. 日志/SWD/电机不互相阻塞。

---

## 13. 决策记录

| 编号 | 决策 | 结果 |
|---|---|---|
| D1 | 板卡 | **CT117E-M4 V1.2（4T Tech）**，G431RBT6，24 MHz HSE |
| D2 | CAN | **FDCAN1 PA11/PA12 + TJA1050 5 V（VBUS J3-3）** |
| D3 | 调试 | **USART1 PA9/PA10**（板载 DAP Link） |
| D4 | OTA | Boot 20 KB + Meta 4 KB + NVS 4 KB + A/B 2×50 KB；2 KB 续传 |
| D5 | 电机 | **方案 C（选定）**：CT117E 只做 CAN/UDS/OTA 节点，电机功率级不接实机；A/B 仅作为后续扩展 |

### 待确认

| 编号 | 问题 | 影响 |
|---|---|---|
| D6 | 你的电机功率级是 **3 输入 + 3 EN**、**6 输入**，还是还没有？ | 决定 A/B/C |
| D7 | 电机极对数、母线电压、相电流 | 决定驱动器选型（DRV8313/DRV8332） |
| D8 | 是否接受放弃 G431 USB（PA11/PA12 做 CAN） | 不影响 DAP Link 调试 |

---

## 14. 命令

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

west build -b nucleo_g431rb applications/stm32g4/ct117e_fan_node/app -d build/ct117e_fan_app --pristine
west build -b nucleo_g431rb applications/stm32g4/ct117e_fan_node/boot -d build/ct117e_fan_boot --pristine

openocd -f interface/cmsis-dap.cfg -f target/stm32g4x.cfg `
  -c "program build/ct117e_fan_boot/zephyr/zephyr.elf verify reset exit"
```

G4 HAL 依赖：

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\modules\hal\stm32
git -c http.proxy= -c https.proxy= sparse-checkout add stm32cube/stm32g4xx
```

---

## 15. 诚实边界

- CT117E 板上**没有三相逆变器**；电机必须外接，方案 A/B/C 三选一。
- 扩展口**没有六路互补 PWM**；PA8/9/10 被 LCD_RD/USART1 占用，PB13/14/15 只有低侧通道且与 NOR Flash 共用。
- 方案 A 的 3 输入 + 3 EN 依赖驱动器带独立 EN；若驱动器无 EN，浮空相无法实现。
- PA11/PA12 做 CAN 后，G431 USB Device 不可用；板载 DAP Link 的 USB 仍可调试。
- PA1–PA7 与板上 AO/POT 网络共用，必须断开跳线/0R，否则 ADC 读数被运放/电位器污染。
- 128 KB 没有第三 Backup；两个槽都坏只能停 Boot。
- Classic CAN only；UDS seed/key 为演示级。

---

## 附录 A：TJA1050 接线速查

```
PA12 (J1-2) ──→ TJA1050 TXD (1)
PA11 (J1-1) ←── TJA1050 RXD (4)
J3-3 VBUS 5V ─→ TJA1050 VCC (3)
J3-2 GND ─────→ TJA1050 GND (2)
TJA1050 S ────→ GND (8)
TJA1050 CANH ─→ PCAN CANH
TJA1050 CANL ─→ PCAN CANL
```

- 不要用 PB10–PB15 做 CAN：它们不是 FDCAN 引脚。
- 不要用 PB8/PB9：CT117E 没引出。
- 不要在 PA11/PA12 上再接 USB 设备：CAN 与 USB 二选一。

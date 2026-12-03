# CT117E-M4 CAN 节点：源码调研与可执行实施计划

> 版本：v1.0（2026-12-04）
> 板卡：4T Tech CT117E-M4 V1.2，STM32G431RBT6，128 KB Flash / 32 KB SRAM，24 MHz HSE
> 基线：`C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace`（Zephyr 4.5.99 / west 1.5.0）
> 目标：在现有 CT117E 板上做 **FDCAN1 500 kbps CAN 节点 + DBC 信号 + 超时/Bus-Off + ISO-TP/UDS**；OTA 作为第二阶段门槛项，不阻塞 CAN/UDS 验收。

---

## 0. 结论先行

| 问题 | 调研结论 |
|---|---|
| CAN 控制器 | G431 有 **1 个 FDCAN**，Zephyr 驱动 `can_stm32_fdcan.c` 已在本仓库 |
| CAN 引脚 | **PA11=FDCAN1_RX，PA12=FDCAN1_TX**，AF9；J1-1/J1-2 已引出 |
| 板载 CAN PHY | **没有**。原理图第 2 页只有 J13/J14 USB 隔离跳线，没有 TJA1050/SN65HVD230；CAN 收发器必须外接 |
| USB 冲突 | PA11/PA12 同时是 USB_DM/DP；做 CAN 必须 **断开 J13/J14**，并且固件不启用 USB Device |
| Zephyr 支持 | FDCAN、CAN API、ISO-TP 子系统都在；`fdcan1` 默认 `disabled`，需要 overlay 打开 |
| 现有工程 | 只有 `ct117e_board_test`，**没有 CAN 应用**；旧文档里的 `ct117e_fan_node/app` 目录不存在 |
| 当前体积 | 板测固件 **FLASH 68,288 B / 128 KB（52.10%）**；A/B 的 50 KB 槽放不下，OTA 必须先瘦身 |
| 最大缺口 | 外部 CAN 收发器模块 + USB-CAN 分析仪（或第二 CAN 节点）+ 可用的 DAPLink 烧录 |

**推荐第一动作**：不要先写 UDS。先做 **P1 内部 loopback + 1000 帧**，确认 FDCAN 时钟、过滤器、收发队列正确，再上外部 PHY 和 PCAN。

---

## 1. 硬件核查

### 1.1 板载事实

| 项 | 结论 | 依据 |
|---|---|---|
| MCU | STM32G431RBT6，1× FDCAN | G431 数据手册 / SoC DTS |
| FDCAN1_RX | **PA11 / J1-1** | 原理图第 2 页 J1 |
| FDCAN1_TX | **PA12 / J1-2** | 原理图第 2 页 J1 |
| USB D-/D+ | PA11/PA12，经 **J13/J14** 到 CN5 | `ct117e_usb_led.png` |
| CAN PHY | **板上没有** | 第 2 页无 TJA1050/SN65HVD230 |
| 5 V | J3-3 VBUS | 第 2 页 J3 |
| GND | J3-2 | 第 2 页 J3 |
| 调试 | PA13/PA14 SWD + PA9/PA10 USART1，板载 DAPLink | 第 1 页 |
| LCD/按键/EEPROM | PC0–PC15、PB0–PB2/PA0、PB6/PB7 | 与 CAN 不冲突 |

### 1.2 CAN 收发器选型

**首选：SN65HVD230 / 3.3 V 模块**

- 3.3 V 供电，和 G431 电平直接兼容，不需要考虑 PA11 的 5 V 反灌；
- `RS` 脚经 10 kΩ 下拉到 GND，进入高速模式；
- 模块自带 120 Ω 时不要再并第三个。

**备选：TJA1050 / 5 V 模块**

- VCC 必须接 **J3-3 VBUS 5 V**，不能接 3.3 V；
- `S` 脚接 GND，高速模式；
- **电平注意**：TJA1050 的 TXD 输入高电平阈值典型为 `0.7×VCC ≈ 3.5 V`，G431 的 PA12 只有 3.3 V，可能处在阈值边缘。先确认模块是否自带 3.3 V 稳压/电平转换；没有的话优先换 SN65HVD230，或在 PA12→TXD 加电平转换，不要直接赌。
- TJA1050 的 RXD 是 5 V 推挽输出。PA11/PA12 按 G431 数据手册属于 FT 候选，但**上电前仍要用万用表/引脚表确认 PA11 不被 5 V 反灌**；不确定就串 1 kΩ + 3.3 V 钳位，或改用 SN65HVD230。

### 1.3 最小台架

```text
CT117E J1-1 PA11  ←── PHY RXD
CT117E J1-2 PA12  ──→ PHY TXD
CT117E J3-3 VBUS 5V ─→ TJA1050 VCC（仅 TJA1050）
CT117E J3-2 GND   ───→ PHY GND
PHY CANH/CANL ──双绞──→ USB-CAN（PCAN / CANable）
终端：PHY 侧 120Ω + USB-CAN 侧 120Ω，CANH-CANL 实测 ≈60Ω
J13/J14：必须断开（PA11/PA12 不再接 USB）
```

### 1.4 上电前检查

1. `J13/J14` 两个跳线都断开，万用表确认 PA11/PA12 与 CN5 D-/D+ 不导通；
2. TJA1050 的 VCC 只接 5 V，GND 共地；
3. CANH-CANL 不短路，终端电阻 ≈60Ω；
4. PA12 空闲时约 3.3 V（FDCAN TX 隐性电平），PA11 不被外部 5 V 拉高；
5. USB-CAN 先自发自收，确认 500 kbps 正常，再接入节点。

### 1.5 当前台架拓扑与电脑端路线（2026-12-04 用户确认）

```text
CT117E PA11/PA12
   └─ TJA1050 模块
        └─ CANH/CANL 双绞
             └─ “CAN 转串口/USB-CAN”模块
                  └─ PC（模拟上位机）
```

**关键概念**：`PCAN` 是 PEAK 的硬件+软件生态，**PCAN-View / PCAN-Basic 只能驱动 PEAK 的 PCAN-USB/PCAN-PCI 适配器**，不能把普通“CAN 转串口模块”变成 PCAN 设备。电脑端能不能用 PCAN，取决于中间那个模块到底是什么：

| 中间模块 | 电脑端可用 | 说明 |
|---|---|---|
| **PEAK PCAN-USB** | PCAN-View / PCAN-Basic / `python-can` 的 `pcan` 接口 | 最省事，500 kbps 直接配；适合“电脑模拟上位机” |
| **CANable / candlelight / gs_usb** | `python-can` 的 `gs_usb`，或 candlelight 工具 | 不是 PCAN；但可以写 Python 上位机脚本 |
| **CH340/FT232 + MCU 的“CAN 转串口”** | 串口助手 / `pyserial`，按模块 ASCII 协议解析 | 不是 CAN 适配器，PCAN 完全不认；只能当串口设备 |
| **SLCAN 固件的 USB-CAN** | `python-can` 的 `slcan` 接口 | 走 COM 口，但协议是 SLCAN，不是 PCAN |

**推荐路线**：如果目标是“电脑模拟上位机 + 真实总线闭环”，优先用 **PEAK PCAN-USB + PCAN-View**；如果手上只有 CANable/串口模块，就用 `python-can` 写一个最小上位机，周期发 `0x100`、收 `0x080`，不要执着于 PCAN 软件。两条路线都能完成 P2 的真实总线验收，区别只是电脑端工具不同。

**台架必查**：

1. TJA1050 模块的 TXD 高电平阈值是否兼容 3.3 V；不兼容就换 SN65HVD230 或加电平转换。
2. J13/J14 断开，固件里 USB Device 必须关；PA11/PA12 只给 FDCAN。
3. 终端电阻：TJA1050 侧 120 Ω + USB-CAN 侧 120 Ω，断电测 CANH-CANL ≈60 Ω；USB-CAN 自带 120 Ω 就不要再加。
4. CANH/CANL 不要反接；两端共地；双绞线尽量短。
5. 两端都设 **500 kbps**，采样点 87.5%；先让 USB-CAN 自发自收，再接 STM32。
6. 第一次上电先用 **FDCAN 内部 loopback** 验证控制器，再接 TJA1050 做外部总线，避免把收发器问题误判成 MCU 问题。

---

## 2. 源码核查

### 2.1 已具备的能力

| 能力 | 位置 | 状态 |
|---|---|---|
| FDCAN 控制器节点 | `zephyr/dts/arm/st/g4/stm32g4.dtsi:336` | `fdcan1` 默认 `disabled`，需要 overlay 打开 |
| FDCAN 引脚 pinctrl | `modules/hal/stm32/dts/st/g4/stm32g431r(6-8-b)tx-pinctrl.dtsi:464/473` | `fdcan1_rx_pa11`、`fdcan1_tx_pa12` 已存在 |
| FDCAN 驱动 | `zephyr/drivers/can/can_stm32_fdcan.c` | 支持 start/stop、filter、send、state、manual recover |
| M_CAN 公共层 | `zephyr/drivers/can/can_mcan.c/.h` | 过滤器/FIFO/中断由它实现 |
| ISO-TP | `zephyr/subsys/canbus/isotp` | `CONFIG_ISOTP` 打开即可 |
| 板级驱动 | `applications/stm32g4/ct117e_board_test/src` | LCD、按键、LED、ADC、EEPROM、NOR、USB 可复用/裁剪 |

### 2.2 当前缺口

1. **没有 CAN 应用**：`applications/stm32g4/` 下只有 `ct117e_board_test`。
2. **USB 与 FDCAN 冲突**：板测 `prj.conf` 打开了 `CONFIG_USB_DEVICE_STACK`，CAN 应用必须删掉；J13/J14 也要断开。
3. **板级 DTS 没有 FDCAN pinctrl**：`nucleo_g431rb.dts` 不配置 `fdcan1`，必须在应用 overlay 里写。
4. **旧文档路径不存在**：`CT117E-CAN节点-验收与简历方案.md` 里的 `applications/stm32g4/ct117e_fan_node/app` 没有创建；本计划改用 `ct117e_can_node`。
5. **体积风险**：当前板测 68 KB，已超过 A/B 的 50 KB 槽；CAN 应用即使去掉 USB，估计仍在 58–62 KB。OTA 必须先做体积决策。
6. **LD7/LD8 硬件问题未闭环**：CAN 状态页用 LCD 文本，不要依赖 LD7/LD8 做验收。

---

## 3. 推荐软件架构

```text
applications/stm32g4/ct117e_can_node/
├── CMakeLists.txt
├── prj.conf
├── boards/nucleo_g431rb.overlay
├── src/
│   ├── main.c
│   ├── can_port.c/.h          FDCAN1 初始化、过滤器、发送、状态/ECR
│   ├── can_matrix.c/.h       0x080/0x100/0x180 编解码
│   ├── can_signal.c/.h       DBC 信号、counter、CRC8
│   ├── virtual_motor.c/.h    转速/电流/温度一阶模型
│   ├── safety.c/.h           50 ms 超时、Derate、故障状态机
│   ├── dtc_store.c/.h        DTC + 快照，AT24C02 EEPROM
│   ├── uds_server.c/.h       ISO-TP + UDS 服务
│   ├── board_ui.c/.h         LCD 状态页 + 按键（复用板测驱动）
│   └── board/                从 ct117e_board_test 复制的 LCD/keys/leds/ADC 驱动
├── dbc/ct117e_fan_node.dbc
└── tools/
    ├── can_monitor.py
    ├── can_diag.py
    └── can_ota.py
```

### 3.1 线程/执行体预算

| 执行体 | 周期/触发 | 栈 | 说明 |
|---|---|---|---|
| `can_rx` | CAN 中断 → 消息队列 | 1024 B | 回调只投递，不在 ISR 解析 |
| `can_tx` | 10 ms | 1024 B | 0x080 周期帧；事件帧插队 |
| `safety` | 10–100 ms | 1024 B | 超时、TEC/REC、Bus-Off 恢复 |
| `uds` | ISO-TP 事件 | 2048 B | 单帧/多帧请求 |
| `ui` | 50 ms | 1024 B | LCD 状态页、按键翻页 |
| 主循环 | — | — | 只做初始化和看门狗喂狗 |

### 3.2 复用现有驱动

- **LCD**：`lcd_ct117e.c` 的 8 行文本、局部刷新继续用；CAN 状态页显示 `STATE/TEC/REC/0x080/0x100/UDS`。
- **按键**：B1/B2 翻页，B3 重发测试帧，B4 清 DTC；不要依赖 LD7/LD8。
- **EEPROM**：AT24C02 `0x50` 存 DTC 和快照，掉电保持，不占用 Flash 分区。
- **ADC**：R38/PB12、R37/PB15 可做虚拟目标转速/温度输入，但 CAN 验收不依赖它。
- **频率输入**：R39/PB4、R40/PA15 可做虚拟转速脉冲，P2 以后再加。

---

## 4. 报文与 UDS 设计

### 4.1 帧矩阵（11-bit 标准帧，Classic CAN，DLC=8）

| ID | 方向 | 周期 | 内容 |
|---|---|---|---|
| `0x080` | 节点→PC | 10 ms | 转速、电流、温度、状态、故障码、counter、CRC8 |
| `0x100` | PC→节点 | 100 ms/事件 | 使能、目标转速、复位、清 DTC |
| `0x180` | 节点→PC | 事件 | 状态跳变、故障、DTC 变化 |
| `0x7E0` | PC→节点 | 事件 | UDS 请求 |
| `0x7E8` | 节点→PC | 事件 | UDS 响应 |
| `0x7DF` | PC→节点 | 事件 | UDS 功能寻址（可选） |
| `0x7A0` | PC→节点 | 事件 | OTA 请求（P5） |
| `0x7A8` | 节点→PC | 事件 | OTA 响应（P5） |

### 4.2 0x080 字节布局（修正旧方案的 4-bit CRC 问题）

| 字节 | 信号 | 说明 |
|---|---|---|
| 0–1 | `FanSpeed` | uint16，0–6000 rpm，1 rpm |
| 2–3 | `FanCurrent` | uint16，0–10 A，0.01 A |
| 4 | `FanTemp` | uint8，-40–125 °C，偏移 40 |
| 5 | `State` + `Counter` | bit0–2 状态；bit4–7 4-bit 滚动计数 |
| 6 | `FaultCode` | 0 none / 1 overcurrent / 2 overtemp / 3 busoff / 4 timeout |
| 7 | `CRC8` | 对 byte0–6 计算，poly 0x1D，init 0xFF |

旧方案把 CRC 放在 4 bit 里，实际只能叫 CRC4；本计划改为 **独立 byte7 的 CRC8**，counter 放 byte5 高 4 位，避免“假 CRC8”。

### 4.3 0x100 命令布局

| 字节 | 信号 |
|---|---|
| 0 | `Enable` 0/1 |
| 1–2 | `TargetSpeed` uint16 rpm |
| 3 | `Reset` 0/1 |
| 4 | `ClearDtc` 0/1 |
| 5 | `Counter` 0–15 |
| 6 | `CRC8` 对 byte0–5 |
| 7 | 保留 0x00 |

### 4.4 状态机与安全

```text
INIT → STANDBY → RUN → DERATE → FAULT
```

- `0x100` 50 ms 未收到 → `DERATE`，目标转速 800 rpm，DTC `0xC100`；
- 连续收到 3 帧有效 0x100 才回 `RUN`，避免抖动；
- TEC ≥ 256 或 `CAN_STATE_BUS_OFF` → `FAULT`，DTC `0xC200`；
- Bus-Off 后 `can_recover()`，目标恢复时间 **<500 ms**（旧文档写 <200 ms，先按实测记录，不先写死）；
- 连续 3 次 1 s 内恢复失败 → 锁存，等 0x100 复位。

### 4.5 DTC 存储

| DTC | 含义 |
|---|---|
| `0xC100` | 命令超时 |
| `0xC101` | 报文 CRC/计数连续错 3 次 |
| `0xC200` | Bus-Off |
| `0xC201` | 错误被动（TEC/REC >127 持续 100 ms） |
| `0xC300`–`0xC303` | 虚拟过压/欠压/过温/过流 |
| `0xC500` | OTA 回滚（P5） |

- 存 **AT24C02** 偏移 `0x10`，每条 16 B，带 magic + CRC；
- UDS `0x19 02` 读数量、`0x19 04` 读快照、`0x14` 清除；
- 上电加载，掉电 10 s 后仍可读。

### 4.6 UDS 服务（P4）

| 服务 | 用途 | 验收 |
|---|---|---|
| `0x10` | 会话控制 | 默认/扩展/编程会话 |
| `0x14` | 清 DTC | 清后 `0x19` 数量 0 |
| `0x19` | 读 DTC | 数量 + 快照 |
| `0x22` | 读数据 | 转速/电流/温度/版本/状态 |
| `0x27` | 安全访问 | 演示级 seed/key；错误 key → NRC 0x35 |
| `0x2E` | 写数据 | 目标转速/配置；越界 → NRC 0x31 |
| `0x31` | 例程控制 | 自检/清故障 |
| `0x3E` | Tester Present | 保持会话 |

- ISO-TP：`0x7E0/0x7E8`，BlockSize=0，STmin=10 ms；
- 单帧：`22 F1 90`；多帧：`19 04` 快照；
- NRC：0x11/0x12/0x13/0x22/0x31/0x33/0x35。

---

## 5. 分阶段实施计划

### P0：硬件台架与烧录链路（0.5–1 天）

**做**

- 断开 J13/J14；J1-1/2 接 PHY；J3-2/3 接 GND/5V（TJA1050）；
- 量 CANH-CANL ≈60Ω；USB-CAN 500 kbps 自发自收；
- DAPLink 重新枚举，OpenOCD 能 `init`；确认 PA12 空闲 3.3 V。

**交付**

- `docs/CT117E-CAN-台架接线.md` + 接线照片 + 电阻读数；
- 一页硬件检查记录（日期/板号/PHY 型号/终端电阻）。

**通过标准**

- `openocd ... init` 成功；USB-CAN 能自发自收；J13/J14 确实断开。

**当前已知阻塞**

- OpenOCD 0.12 对 DAPLink HID 报 `CMSIS-DAP command CMD_INFO failed`；先拔插 DAPLink USB 或按复位键，必要时用 `cmsis_dap_backend hid` 再试。

---

### P1：FDCAN 最小端口 + 内部 loopback（1–1.5 天）

**代码**

- 新建 `applications/stm32g4/ct117e_can_node`；
- overlay：

```dts
&fdcan1 {
    status = "okay";
    pinctrl-0 = <&fdcan1_rx_pa11 &fdcan1_tx_pa12>;
    pinctrl-names = "default";
    bitrate = <500000>;
    sample-point = <875>;
};
```

- `prj.conf`：`CONFIG_CAN=y`、`CONFIG_CAN_STM32_FDCAN=y`、`CONFIG_CAN_MANUAL_RECOVERY_MODE=y`、`CONFIG_ISOTP` 暂不开、**不启用 USB**；
- `can_port.c`：`can_start()`、`can_set_mode(CAN_MODE_LOOPBACK)`、`can_add_rx_filter_msgq()`、`can_send()`、`can_get_state()`、`can_get_core_clock()`；
- 先打印实际 FDCAN 时钟和 `can_calc_timing()` 结果，不硬编码 85 MHz。

**验收 C1**

- loopback 发 1000 帧，收到 1000 帧，0 丢失；
- 过滤器只放 0x080 时，0x100 不应进队列；
- 错误帧/总线状态可读，`can_get_state()` 从 STOPPED → ERROR_ACTIVE。

**注意**

- 内部 loopback 不需要外部 PHY，是当前没有收发器时唯一能先做的实板验证；
- 不要把 loopback 结果当成“总线验收”，P2 必须上真实 PHY。

---

### P2：0x080/0x100/0x180 + DBC + 虚拟电机（1–1.5 天）

**代码**

- `can_matrix.c`：组帧/拆帧；
- `can_signal.c`：CRC8、counter、范围检查；
- `virtual_motor.c`：目标转速 → 实际转速/电流/温度一阶模型；
- `can_tx` 10 ms 线程；`0x180` 状态跳变即时发；
- `dbc/ct117e_fan_node.dbc`：0x080/0x100/0x180 信号定义。

**验收 C2–C4**

- USB-CAN 抓 0x080 10 s：1000 帧，周期 10 ms ±1 ms；
- `cantools` 按 DBC 解码，转速/电流/温度/状态/故障码正确；
- 发 `0x100` 目标 3000 rpm，5 ms 内状态变化，0x080 跟随；
- 触发故障，0x180 10 ms 内发出。

---

### P3：超时、DTC、Bus-Off、TEC/REC（1.5 天）

**代码**

- `safety.c`：50 ms 超时、3 帧恢复、状态机；
- `dtc_store.c`：AT24C02 读写、magic/CRC、快照；
- `can_port_read_ecr()`：直接读 FDCAN `ECR`（M_CAN 偏移 `0x40`，TEC bit7:0，REC bit14:8）；
- Bus-Off：`can_recover()`，连续失败锁存；
- LCD 状态页：`STATE/TEC/REC/FAULT/UDS`。

**验收 C5–C7**

- 停发 0x100 50 ms → Derate、800 rpm、DTC C100；
- 拔 CANH 制造 Bus-Off → DTC C200，`can_recover()` 后恢复 <500 ms（记录实际值）；
- TEC/REC 串口/LCD 可观察；
- 断电 10 s 后 `0x19 02` 仍能读到 DTC。

---

### P4：ISO-TP + UDS + 上位机工具（2 天）

**代码**

- `uds_server.c`：0x10/0x14/0x19/0x22/0x27/0x2E/0x31/0x3E；
- `isotp_bind()`：rx 0x7E0、tx 0x7E8，BlockSize=0，STmin=10 ms；
- `tools/can_diag.py`：扫描、读版本、读 DTC、安全访问、清故障；
- `tools/can_monitor.py`：python-can 实时抓包/解码。

**验收 C8–C9**

- `22 F1 90` 单帧正确响应；
- `19 04` 多帧 FF/CF/FC 正确，快照内容对；
- `27 01/02` 正确 key 解锁，错误 key 返回 NRC 0x35；
- `0x7DF` 功能寻址可选通过。

---

### P5：OTA（可选，3–5 天，必须先过体积门槛）

**先做决策，不要直接写 Boot**

| 方案 | 条件 | 代价 |
|---|---|---|
| A/B 内部 Flash | App ≤48–50 KB | 当前 68 KB，必须去掉 USB + LCD/字体，或大幅裁 Zephyr |
| 外部 SPI NOR 暂存 | 板上 U9 已焊、J 跳线可切 SPI | 需要重新启用 SPI2，PB12–15 让给 NOR；Boot 从 NOR 拷贝到内部 App |
| 单槽 + 外部 NOR 回滚 | U9 可用 | 无 A/B，升级失败靠 NOR 旧镜像恢复 |

**硬预算**

- Boot 20 KB + Meta 4 KB + NVS 4 KB + A/B 50 KB×2 = 128 KB；
- Boot 20 KB 非常紧，先做 **8 KB 裸机 FDCAN + ISO-TP 原型**，超 20 KB 就改 24 KB 并重算 A/B；
- OTA 传输用 `0x7A0/0x7A8`，**128 B ISO-TP 块**，Flash 按 2 KB 页缓冲写；
- 2 KB 边界续传、CRC32、ACK/NAK、5 s 确认、失败回滚；
- 测试镜像 ≤45 KB，不要承诺 100 KB。

**验收 C10**

- 45 KB 镜像 CAN 升级成功，CRC 正确；
- 传 20 KB 后复位，从 2 KB 边界继续；
- 坏 CRC/未确认 → 回滚旧槽，DTC C500。

---

### P6：验收与证据包（1 天）

- 1 小时浸泡：0x080 10 ms 连续发，0 丢失；
- 日志/USB-CAN/UDS 并发不阻塞；
- 抓包、DBC 解码、Bus-Off、DTC 掉电、UDS 单/多帧截图；
- `README.md` + 验收报告 + 简历 bullet（数字按实测改）。

---

## 6. 验收矩阵

| 编号 | 测试 | 通过标准 |
|---|---|---|
| C0 | 物理层 | CANH-CANL ≈60Ω；PA12 空闲 3.3 V；J13/J14 断开 |
| C1 | 内部 loopback | 1000 帧 0 丢失；过滤器只放行目标 ID |
| C2 | 0x080 周期 | 10 s 1000 帧，0 丢失，10 ms ±1 ms |
| C3 | DBC 解码 | 转速/电流/温度/状态/故障码正确 |
| C4 | 0x100 响应 | 5 ms 内状态变化，0x080 跟随 |
| C5 | 超时降级 | 50 ms 无 0x100 → 800 rpm/Derate/C100 |
| C6 | Bus-Off | TEC≥256 → C200；`can_recover()` 后 <500 ms 恢复 |
| C7 | DTC 掉电 | 断电 10 s 后 `19 02` 仍可读 |
| C8 | UDS 单帧 | `22 F1 90` 正确，无 NRC |
| C9 | UDS 多帧 | `19 04` FF/CF/FC 正确 |
| C10 | OTA（可选） | 45 KB 升级 + 2 KB 续传 + 坏镜像回滚 |
| C11 | 浸泡 | 1 h 0x080 0 丢失 |
| C12 | 体积 | CAN App ≤50 KB（A/B 方案）或明确走外部 NOR |

---

## 7. 关键风险与决策门

| 风险 | 影响 | 处理 |
|---|---|---|
| 板上没有 CAN PHY | 无法上真实总线 | 先 loopback；买 SN65HVD230/TJA1050 模块；没有模块就只做 C1 |
| TJA1050 5 V | PA11 可能过压 | 优先 SN65HVD230；TJA 必须确认 FT，必要时 RXD 分压 |
| J13/J14 未断开 | USB 加载 PA11/PA12，CAN 失败 | P0 万用表确认断开 |
| DAPLink HID | 无法烧录 | 拔插/复位 DAPLink；`cmsis_dap_backend hid`；仍失败换调试器 |
| 当前 App 68 KB | A/B 50 KB 放不下 | P5 前必须瘦身或改外部 NOR |
| Boot 20 KB | 裸机 FDCAN+ISO-TP 超预算 | 先做 8 KB 原型；超了就改 24 KB 并重算槽 |
| Bus-Off 恢复目标 | <200 ms 可能不实 | 先按 <500 ms 验收，实测后再写简历数字 |
| LD7/LD8 常亮 | 不能用 LED 做状态 | CAN 状态用 LCD 文本/PCAN 抓包 |
| 24 MHz HSE/PLL | FDCAN 时钟算错 | P1 打印 `can_get_core_clock()`，以实际值为准 |

**决策门**

- **G0**：有没有 CAN 收发器 + USB-CAN？没有 → 只做 loopback，不进入 P2。
- **G1**：DAPLink 能否稳定烧录？不能 → 先修调试链路。
- **G2**：CAN App 体积能否 ≤50 KB？不能 → OTA 走外部 NOR 或单槽方案，或砍 LCD。
- **G3**：U9 SPI NOR 是否已焊？决定 P5 走内部 A/B 还是外部暂存。

---

## 8. 命令与工具

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

# 构建 CAN 节点
west build -b nucleo_g431rb applications/stm32g4/ct117e_can_node `
  -d build/ct117e_can_node --pristine

# 烧录（DAPLink 恢复后）
openocd -f interface/cmsis-dap.cfg -f target/stm32g4x.cfg `
  -c "adapter speed 1000" `
  -c "program build/ct117e_can_node/zephyr/zephyr.hex verify reset exit"

# 上位机
python -m pip install python-can cantools
python tools/can_monitor.py --interface slcan --channel COM7 --bitrate 500000
python tools/can_diag.py --interface slcan --channel COM7 --bitrate 500000 scan
```

- PCAN：`--interface pcan --channel PCAN_USBBUS1`；
- CANable/slcan：`--interface slcan --channel COMx`；
- 没有 USB-CAN 时，P1 的 loopback 仍可做，但 C2 以后无法验收。

---

## 9. 完成定义（DoD）

1. P0–P4 全部通过，C0–C9、C11 有证据；
2. 500 kbps 双向 1000 帧 0 丢失，0x080 10 ms ±1 ms；
3. 50 ms 超时降级、Bus-Off 恢复、DTC 掉电保持；
4. UDS 单帧/多帧 + 4 个 NRC 正确；
5. CAN App 体积明确：≤50 KB 走 A/B，或明确走外部 NOR；
6. OTA（若做）45 KB 镜像 + 2 KB 续传 + 坏镜像回滚；
7. `README` + 验收报告 + 抓包/截图 + 简历 bullet 可直接用。

---

## 10. 第一周执行清单

| 天 | 任务 | 产出 |
|---|---|---|
| D1 | P0 接线/终端/PA11/PA12 检查；新建 app 骨架 | 接线记录 + 空工程可编译 |
| D2 | P1 overlay + can_port + loopback 1000 帧 | C1 日志 |
| D3 | P2 0x080/0x100/0x180 + DBC | C2/C3 抓包 |
| D4 | P2 虚拟电机 + C4 响应 | 0x080 动态数据 |
| D5 | P3 超时 + DTC EEPROM | C5/C7 |
| D6 | P3 Bus-Off/TEC-REC + LCD 状态页 | C6 日志 |
| D7 | P4 ISO-TP + UDS 单帧 | C8 |

第二周做 UDS 多帧/NRC、工具、浸泡和体积决策；OTA 单独立项。

---

## 11. 诚实边界

- CT117E **没有板载 CAN 收发器**，没有 PHY 就只能做内部 loopback；
- PA11/PA12 做 CAN 后，G431 USB Device 不可用，但 DAPLink 的 SWD/UART 不受影响；
- TJA1050 是 5 V 器件，不是所有 G431 引脚都适合直接接 5 V RXD；优先 3.3 V SN65HVD230；
- 当前 68 KB 固件放不进 50 KB A/B 槽，OTA 不是“再写个 Boot”那么简单；
- `0xC200` Bus-Off 的 <200 ms 恢复是目标，不是已实测事实，最终写实际值；
- 旧文档里的 `ct117e_fan_node` 目录不存在，本计划以 `ct117e_can_node` 为准。

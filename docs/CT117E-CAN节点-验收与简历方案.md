# CT117E CAN 节点：验收与简历输出方案

> 版本 v1.2（2026-12-03）
> 板卡：CT117E-M4 V1.2（4T Tech），STM32G431RBT6，24 MHz HSE
> 范围：**方案 C** —— CT117E 只做 CAN 节点 + UDS + CAN OTA；电机功率级不接实机。
> 目标：把 CAN 总线验收做扎实，形成可写进简历的汽车电子项目经历。
>
> **实施入口已更新**：以 `docs/CT117E-CAN节点-源码调研与实施计划.md` 为准；应用目录为 `applications/stm32g4/ct117e_can_node`，本文旧文中的 `ct117e_fan_node/app` 尚未创建。

---

## 0. 决策与边界

| 项 | 结论 |
|---|---|
| 板卡角色 | **CAN 节点**：FDCAN1 + TJA1050 + PCAN，500 kbps |
| 电机 | **本期不接实机**；不做功率级、不做相电流采样、不跑真实电机 |
| 仍然保留 | 0x080 报文里的转速/电流/温度用“虚拟电机模型”生成，保证 DBC 信号真实可测 |
| 可选加分 | PB13/14/15 出 3 路 PWM、PB10/11/12 出 3 路 EN，用逻辑分析仪验证六步换相波形；**不接功率级** |
| 验收核心 | 500 kbps 收发、DBC 信号、Bus-Off/超时降级、UDS、A/B OTA |
| 不做 | 六路互补 PWM 焊线、真实 BLDC 驱动、CAN FD、整车网络 |

### 0.1 为什么选 C

- CT117E 板上**没有三相逆变器/栅极驱动**，扩展口也给不出六路互补 PWM；
- 你的目标是“验收 CAN 总线 + 汽车电子项目经历”，不是电机功率级；
- 把时间投在 **FDCAN、DBC、Bus-Off、UDS、OTA** 上，面试含金量更高，也不会因为电机硬件卡住。

---

## 1. 硬件台架

### 1.1 接线

```
CT117E J1-2 PA12 (FDCAN1_TX) ──→ TJA1050 TXD
CT117E J1-1 PA11 (FDCAN1_RX) ←── TJA1050 RXD
CT117E J3-3 VBUS 5V          ──→ TJA1050 VCC
CT117E J3-2 GND              ──→ TJA1050 GND
TJA1050 S                    ──→ GND
TJA1050 CANH / CANL          ──→ PCAN CANH / CANL（双绞）
终端电阻                      ──→ TJA1050 侧 120Ω + PCAN 侧 120Ω
调试日志                      ──→ USART1 PA9/PA10（板载 DAP Link UART，115200）
调试/烧录                     ──→ 板载 DAP Link SWD（PA13/PA14）
```

### 1.2 硬件检查

- TJA1050 是 5 V 器件，VCC 必须 5 V；PA11/PA12 按 G431 数据手册为 FT，但 M0 用万用表/引脚表复核；不是 FT 就 RXD 分压或换 SN65HVD230。
- PA11/PA12 做 CAN 后，G431 USB Device 不可用；DAP Link 的 USB 仍可调试。
- PCAN 驱动装好，`PCAN-View` 能看 500 kbps 报文；终端电阻用万用表量 CANH-CANL ≈ 60Ω。
- 不要用 PB10–PB15 做 CAN；它们不是 FDCAN 引脚。PB8/PB9 没引出。

### 1.3 可选 PWM 波形台架（加分项，不接功率级）

- PB13/14/15 = TIM1_CH1N/2N/3N；PB10/11/12 = GPIO EN。
- 逻辑分析仪抓 6 路：3 路 PWM + 3 路 EN，验证六步换相表和 1 µs 软件死区。
- 用前拆掉 NOR Flash 的 R42/R43 0R/跳线；不接电机，只出波形。
- 这部分可以写“电机控制接口预留 + 波形验证”，**不要写成“驱动实机电机”**。

---

## 2. 软件范围

```
App（Zephyr）
├── fdcan_port        FDCAN1 500k、ID 过滤、中断收、错误状态
├── can_signal        DBC 打包/解析、counter+CRC8、10ms 周期
├── virtual_motor     转速/电流/温度一阶模型（替代真实电机）
├── safety            超时 50ms → 安全转速 + DTC
├── dtc_store          DTC + 快照，NVS 掉电保持
├── uds_server         ISO-TP + 0x10/0x14/0x19/0x22/0x27/0x2E/0x31/0x3E
└── ota_app_hook       0x10 02 跳 Boot；5s 确认

Boot（裸机 20 KB）
└── FDCAN + ISO-TP + 0xAA + Flash + Meta + CRC32 + 2 KB 续传
```

### 2.1 虚拟电机模型（让 0x080 有真实信号）

没有电机，但 0x080 不能发假常数。用一个简单一阶模型：

```
目标转速 = 0x100 命令（rpm）
实际转速 += (目标 - 实际) * k / 1000     // 1 kHz 更新
电流     = 0.02 * 实际转速 + 0.3         // A，空载模型
温度     += (电流^2 * 0.5 - 温度) * kT   // 一阶热模型
```

- 超时/故障时目标转速切到安全值（如 800 rpm），电流/温度随之下降；
- 这样 0x080 的转速、电流、温度、状态、故障码都有可观测变化，DBC 解码和 UDS 快照才有意义；
- 简历里写“虚拟电机遥测模型”，不写“实机驱动”。

---

## 3. CAN 总线设计

### 3.1 帧定义

| ID | 方向 | 周期 | 内容 |
|---|---|---|---|
| `0x080` | 节点→PC | 10 ms | 转速、电流、温度、状态、故障码、counter、CRC8 |
| `0x100` | PC→节点 | 事件/100 ms | 使能、目标转速、复位、清故障 |
| `0x180` | 节点→PC | 事件 | 状态跳变、故障事件、DTC 变化 |
| `0x7E0` | PC→节点 | 事件 | UDS 请求 |
| `0x7E8` | 节点→PC | 事件 | UDS 响应 |
| `0x7A0` | PC→节点 | 事件 | OTA 请求 |
| `0x7A8` | 节点→PC | 事件 | OTA 响应 |

### 3.2 0x080 字节布局（示例）

| 字节 | 信号 | 说明 |
|---|---|---|
| 0–1 | `FanSpeed` | 0–6000 rpm，分辨率 1 rpm |
| 2–3 | `FanCurrent` | 0–10 A，分辨率 0.01 A |
| 4 | `FanTemp` | -40–125 °C，偏移 40，分辨率 1 °C |
| 5 | `FanState` | 0 Init / 1 Standby / 2 Run / 3 Derate / 4 Fault |
| 6 | `FaultCode` | 0 none / 1 overcurrent / 2 overtemp / 3 busoff / 4 timeout |
| 7 | `AliveCounter`(4b) + `CRC8`(4b) | 滚动计数 + CRC8 |

- 10 ms 周期；状态跳变/故障事件用 0x180 即时发，不等下一个 0x080。
- CRC8：多项式 0x1D、初值 0xFF；counter 每帧 +1，回绕 0–15。

### 3.3 接收

- FDCAN 中断接收，ID 过滤只放 0x100/0x7E0/0x7A0；0x080/0x180 只发。
- 回调内只做：取 ID/长度/数据指针 → 投递到消息队列；解析在线程。
- 队列深度 8；溢出计数并置 DTC。

### 3.4 超时与降级

- 0x100 超时 50 ms → 目标转速切安全值 800 rpm，状态 `Derate`，DTC `0xC100`。
- 超时恢复后需收到 3 帧有效 0x100 才回 `Run`，避免抖动。
- 0x7E0/0x7A0 超时只影响诊断/OTA，不影响风机状态。

### 3.5 Bus-Off 与错误计数

- 读 FDCAN `ECR` 的 TEC/REC；`can_get_state()` 判 ERROR_ACTIVE / ERROR_PASSIVE / BUS_OFF。
- TEC > 127 → 错误被动预警；TEC ≥ 256 → Bus-Off。
- Bus-Off：目标转速切安全值，DTC `0xC200`，尝试 `can_stop()` + `can_start()` 重同步；恢复 <200 ms。
- 连续 3 次 1 s 内恢复失败 → 锁存，等 0x100 复位命令。

### 3.6 DTC

| DTC | 含义 | 触发 |
|---|---|---|
| `0xC100` | 命令超时 | 0x100 50 ms 未收到 |
| `0xC101` | 报文 CRC/计数错 | CRC8 或 counter 连续错 3 次 |
| `0xC200` | Bus-Off | TEC ≥ 256 |
| `0xC201` | 错误被动 | TEC/REC > 127 持续 100 ms |
| `0xC300` | 过压 | 虚拟母线 > 28 V |
| `0xC301` | 欠压 | 虚拟母线 < 18 V |
| `0xC302` | 过温 | 虚拟温度 > 110 °C |
| `0xC303` | 过流 | 虚拟电流 > 8 A |
| `0xC500` | OTA 回滚 | 新 App 未确认 |

- DTC 存 NVS；快照含转速/电流/温度/状态/uptime。
- UDS `0x19 02` 读数量、`0x19 04` 读快照、`0x14` 清故障。

---

## 4. UDS / ISO-TP

| 服务 | 用途 | 验收点 |
|---|---|---|
| `0x10` | 会话控制 | 默认/编程/扩展会话切换；`0x10 02` 跳 Boot |
| `0x14` | 清除 DTC | 清后 `0x19` 数量为 0 |
| `0x19` | 读 DTC | 数量/快照可读，掉电保持 |
| `0x22` | 读数据 | 转速/电流/温度/版本/状态 |
| `0x27` | 安全访问 | seed/key 演示级；错误 key → NRC 0x35 |
| `0x2E` | 写数据 | 写目标转速/配置；越界 → NRC 0x31 |
| `0x31` | 例程控制 | 启动/停止/自检 |
| `0x3E` | Tester Present | 保持会话 |

- ISO-TP：`0x7E0/0x7E8`，FF/CF/FC，BlockSize=0，STmin=10 ms；多帧读版本/快照。
- NRC：0x11 服务不支持、0x12 子功能不支持、0x13 长度错、0x22 条件不满足、0x31 越界、0x33 安全拒绝、0x35 key 错。
- 单帧/多帧都要有：`0x22 F1 90`（单帧）、`0x19 04`（多帧）。

---

## 5. A/B OTA

| 项 | 值 |
|---|---|
| Boot | 20 KB @ `0x08000000` |
| Meta | 4 KB @ `0x08005000` |
| NVS | 4 KB @ `0x08006000` |
| Slot A | 50 KB @ `0x08007000` |
| Slot B | 50 KB @ `0x08013800` |
| 续传块 | 2 KB |
| 校验 | CRC32（IEEE 802.3） |
| 重传 | ACK/NAK，NAK 重发当前块 |
| 回滚 | 新 App 5 s 内未确认 → 切回旧槽 |

- 本期测试镜像 **≤45 KB**（App 槽 50 KB）；不要写“100 KB 镜像”，会穿帮。
- 流程：`0x10 02` → Meta READY → 跳 Boot → 擦非活动槽 → 2 KB 块写入 → CRC32 → 切 active → 跳新 App → 5 s 确认。
- 断点续传：每块写完更新 Meta offset；掉电/复位后从 offset 继续。
- 回滚：新 App 连续 3 次启动失败或 5 s 未确认 → `confirmed=0`，切回旧槽，DTC `0xC500`。
- 升级异常（CRC 错/长度错/超时）→ 不切槽，DTC `0xC101`。

---

## 6. 验收矩阵

| 编号 | 测试 | 步骤 | 通过标准 | 证据 |
|---|---|---|---|---|
| T1 | 物理层 | PCAN-View 500k，量 CANH-CANL 电阻 | ≈60Ω；能收 0x080 | 照片/电阻读数 |
| T2 | FDCAN 回环 | 内部 loopback 发 1000 帧 | 0 丢失 | 日志 |
| T3 | 周期报文 | PCAN 抓 0x080 10 s | 1000 帧，0 丢失，周期 10 ms ±1 ms | candump/PCAN 截图 |
| T4 | DBC 解码 | python-can 按 DBC 解码 | 转速/电流/温度/状态/故障码正确 | 解码日志 |
| T5 | 命令响应 | 发 0x100 目标转速 3000 | 5 ms 内状态变化；0x080 转速跟随 | 抓包 |
| T6 | 事件报文 | 触发故障/状态跳变 | 0x180 10 ms 内发出 | 抓包 |
| T7 | 超时降级 | 停发 0x100 50 ms | 目标转速 800 rpm，状态 Derate，DTC 0xC100 | 抓包 + UDS 读 DTC |
| T8 | Bus-Off | 拔 CANH/短接，TEC 到 256 | 进入 Bus-Off，DTC 0xC200；恢复后 <200 ms 重新通信 | 抓包 + 日志 + 示波器 |
| T9 | 错误被动 | 制造 ACK/位错误，TEC 96–127 | 状态 ERROR_PASSIVE，DTC 0xC201 | 日志 |
| T10 | UDS 单帧 | `22 F1 90` 读版本 | 正确响应，无 NRC | 截图/日志 |
| T11 | UDS 多帧 | `19 04` 读快照 | FF/CF/FC 正确，快照内容对 | 抓包 |
| T12 | UDS 安全 | `27 01/02` 正确/错误 key | 正确解锁；错误 NRC 0x35 | 日志 |
| T13 | DTC 掉电 | 触发 DTC，断电 10 s 再上电 | `19 02` 仍可读 | 截图 |
| T14 | OTA 正常 | 45 KB 镜像，CAN 升级 | 升级成功，CRC 对，新 App 运行 | OTA 日志 |
| T15 | OTA 续传 | 传 20 KB 后复位，再继续 | 从 2 KB 边界继续，不重传已写块 | 日志 |
| T16 | OTA 回滚 | 新 App 不确认/坏 CRC | 切回旧槽，DTC 0xC500 | 日志 |
| T17 | 实时性 | DWT 测 FDCAN 回调/10ms 线程 | 回调 <100 µs，10ms 抖动 <1 ms | 串口打印 |
| T18 | 日志不阻塞 | 115200 持续打印 + CAN 满负荷 | 0x080 不掉帧 | 抓包 |
| T19 | 可选 PWM | 逻辑分析仪抓 PB13/14/15 + PB10/11/12 | 六步表正确，死区 ≈1 µs | 波形图 |

### 6.1 Bus-Off 注入方法

- 最简：拔掉节点 CANH（或 CANL），PCAN 仍在总线上；节点收不到 ACK，TEC 递增 → Bus-Off。
- 恢复：插回 CANH，节点 `can_stop/start` 或自动恢复；抓 0x080 恢复时间。
- 记录 TEC/REC 变化：串口打印 ECR，或 UDS 0x22 读错误计数。

### 6.2 超时注入方法

- PCAN 脚本停发 0x100 50 ms；观察 0x080 的 `FanState=Derate`、`FanSpeed=800`。
- 再恢复发 0x100 3 帧，观察回 `Run`。

### 6.3 OTA 断点续传注入

- 传 20 KB 后给节点复位（或拔电），重新上电；上位机从 Meta offset 继续。
- 校验：已写块不重复写，最终 CRC 正确。

---

## 7. 执行计划

| 里程碑 | 内容 | 验收 | 预估 |
|---|---|---|---|
| M0 | 板卡 bring-up：24 MHz HSE、USART1 PA9/10 日志、SWD、TJA1050 接线、PA11/12 电平确认 | 日志正常；PCAN 能收错误帧/无帧 | 1 d |
| M1 | FDCAN1 PA11/PA12，500 kbps，ID 过滤，中断收发，内部 loopback | T1/T2 通过 | 1.5 d |
| M2 | DBC/0x080/0x100/0x180，counter+CRC8，虚拟电机模型 | T3–T6 通过 | 1 d |
| M3 | 超时降级、DTC、Bus-Off/TEC-REC 恢复 | T7–T9、T13 通过 | 1.5 d |
| M4 | ISO-TP + UDS 全服务 + NRC | T10–T12 通过 | 1.5 d |
| M5 | 裸机 Boot + A/B + 2 KB 续传 + CRC32 + 回滚 | T14–T16 通过 | 2 d |
| M6 | 验收报告、抓包/截图、README、简历 bullet | T17–T18；证据包齐 | 1 d |

总计约 **9.5 个工作日**；不含买 TJA1050/PCAN 的物流。

---

## 8. 证据包（简历/面试直接用）

```
docs/acceptance/
├── 01_wiring.jpg                 # 接线照片
├── 02_can_termination.jpg        # 60Ω 读数
├── 03_0x080_10ms.png             # PCAN 周期抓包
├── 04_dbc_decode.log             # python-can 解码
├── 05_timeout_derate.png         # 超时降级抓包
├── 06_busoff_recovery.png        # Bus-Off + 恢复
├── 07_uds_single_frame.png       # 0x22 单帧
├── 08_uds_multi_frame.png        # 0x19 多帧
├── 09_dtc_power_cycle.png        # 掉电保持
├── 10_ota_success.log            # OTA 成功
├── 11_ota_resume.log             # 2 KB 续传
├── 12_ota_rollback.log           # 回滚
├── 13_pwm_optional.png           # 可选 PWM 波形
└── 验收报告.md
```

验收报告模板：

```markdown
# CT117E CAN 节点验收报告
- 日期/版本/板卡/工具
- 测试项与结果表（T1–T19）
- 关键抓包与截图
- 未通过项与原因
- 结论：CAN 节点功能/诊断/OTA 是否可交付
```

---

## 9. 简历写法

### 9.1 项目名

**车载热管理风机 CAN 节点固件（STM32G431 + FDCAN + UDS + A/B OTA）**

### 9.2 Bullet（可直接用，数字按实测改）

- 基于 STM32G431RBT6 + TJA1050 搭建 500 kbps 车载 CAN 节点，完成 FDCAN 初始化、ID 过滤、中断收发与 DBC 信号打包/解析；周期报文 10 ms，实测 1000 帧 0 丢失、抖动 <1 ms。
- 实现总线故障管理：监控 TEC/REC 与 Bus-Off，故障时进入安全转速并置位 DTC；Bus-Off 自动重同步恢复 <200 ms，命令超时 50 ms 触发降级，避免节点失联后执行器失控。
- 实现 ISO 14229 UDS（0x10/0x14/0x19/0x22/0x27/0x2E/0x31/0x3E）与 ISO 15765-2 单帧/多帧（FF/CF/FC）传输，支持 DTC 与快照掉电保持，覆盖下线检测与售后读故障场景。
- 设计 A/B 双分区 IAP Bootloader（Boot 20 KB + A/B 各 50 KB），支持 2 KB 断点续传、CRC32 校验、ACK/NAK 重传与升级失败回滚；通过 CAN 完成 45 KB 应用镜像升级，异常自动切回旧槽。
- 以函数指针抽象传输层，CAN/UART 切换仅注册实例；接收回调只做 ID/长度判定与指针移交，解析落线程，保障 10 ms 周期报文与诊断并发下不丢帧。

### 9.3 面试话术（防追问）

| 追问 | 回答 |
|---|---|
| 为什么用 TJA1050？ | 它只是 PHY；G431 有片上 FDCAN，PA11/PA12 直接出 CAN_TX/RX，TJA1050 负责差分驱动。 |
| 为什么 PA11/PA12？ | G431 FDCAN1 只有 PA11/12 或 PB8/9；CT117E 只引出 PA11/12。 |
| 120Ω 怎么算？ | 两端各 120Ω，并联 60Ω；节点数少时不要多加终端。 |
| Bus-Off 怎么恢复？ | 读 ECR 的 TEC/REC；TEC≥256 进入 Bus-Off，stop/start 重同步；连续失败锁存等复位。 |
| 为什么 A/B 而不是单区？ | 单区升级失败变砖；A/B 写非活动槽，CRC 通过再切，旧槽可回滚。 |
| CRC32 为什么够？ | 传输层有 ACK/NAK + 块 CRC，整镜像再 CRC32；能覆盖传输错误和 Flash 写入错误。 |
| 电机呢？ | 本期节点只做 CAN/UDS/OTA；电机功率级由外部 ESC，节点预留 PWM/ADC 接口，不冒充实机驱动。 |

### 9.4 不要写的话

- 不要写“驱动 24 V/5 A 实机电机”（没接功率级）。
- 不要写“100 KB OTA”（App 槽只有 50 KB，实测镜像 45 KB）。
- 不要写“六路互补 PWM 硬件死区”（本期没焊 PA8/9/10；除非你做了可选项）。
- 不要写“整车网络量产”（只是单节点台架）。

---

## 10. 风险

| 风险 | 缓解 |
|---|---|
| PA11/PA12 非 FT | RXD 分压/SN65HVD230；M0 先确认 |
| TJA1050 5 V 接错 | VCC 只接 J3-3 VBUS；不要接 3.3 V |
| PCAN 驱动/通道 | 先 PCAN-View 自发自收；再上节点 |
| 128 KB 分区紧 | Boot 20K + A/B 50K；App 超 50K 就砍日志/ISO-TP 缓冲 |
| 0x080 信号假 | 用虚拟电机模型，转速/电流/温度有动态；面试如实说 |
| Bus-Off 注入过猛 | 先拔 CANH，不要直接短接电源；恢复前确认 TEC 清零 |
| OTA 镜像过大 | 测试镜像 ≤45 KB；不要承诺 100 KB |

---

## 11. 命令

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

west build -b nucleo_g431rb applications/stm32g4/ct117e_fan_node/app -d build/ct117e_fan_app --pristine
west build -b nucleo_g431rb applications/stm32g4/ct117e_fan_node/boot -d build/ct117e_fan_boot --pristine

openocd -f interface/cmsis-dap.cfg -f target/stm32g4x.cfg `
  -c "program build/ct117e_fan_boot/zephyr/zephyr.elf verify reset exit"

python -m pip install python-can
python tools/can_diag.py scan
python tools/can_ota.py upgrade build/ct117e_fan_app/zephyr/zephyr.bin --resume
```

---

## 12. 完成定义（DoD）

1. T1–T18 全部通过，证据包 `docs/acceptance/` 齐。
2. Boot ≤20 KB、App ≤50 KB；烧录后 1 s 内 0x080 起发。
3. Bus-Off 恢复 <200 ms；超时 50 ms 降级；DTC 掉电保持。
4. UDS 全服务 + 4 个 NRC 正确；ISO-TP 单帧/多帧都通。
5. 45 KB 镜像 CAN 升级成功；2 KB 续传；坏镜像回滚。
6. README + 验收报告 + 简历 bullet 可直接投。

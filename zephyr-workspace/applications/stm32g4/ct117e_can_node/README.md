# ct117e_can_node — CT117E-M4 CAN 应用基座

本目录由 `ct117e_board_test` **完整复制**而来，保留 4T 板的基础驱动（LCD、按键、LED、ADC、频率捕获、I2C、SPI NOR、USB CDC），作为后续 CAN 节点应用的起点。

## 当前状态

| 项 | 状态 |
|---|---|
| 基础驱动 | 已从 `ct117e_board_test` 复制，源码与 overlay 原样保留 |
| CAN | **尚未启用**：`prj.conf` 仍是 USB CDC 配置，overlay 里 `fdcan1` 未打开 |
| 可构建性 | 当前等价于板测镜像；用于先保留基座，避免 CAN 改动污染基础驱动 |

**注意**：PA11/PA12 同时是 USB D-/D+ 和 FDCAN1_RX/TX。真正启用 CAN 前必须：

1. 断开 J13/J14；
2. `prj.conf` 去掉 USB Device 栈，加 `CONFIG_CAN=y`、`CONFIG_CAN_STM32_FDCAN=y`；
3. overlay 里 `&usb { status = "disabled"; };`，并给 `&fdcan1` 配 `fdcan1_rx_pa11` / `fdcan1_tx_pa12`；
4. 外接 TJA1050/SN65HVD230 与 USB-CAN，按 500 kbps、两端 120 Ω 做台架。

## 构建

```powershell
west build -p always -d build\ct117e_can_node -b nucleo_g431rb applications\stm32g4\ct117e_can_node
```

当前构建产物仍是板测功能，不代表 CAN 已经跑通。

## 后续入口

CAN 的硬件核查、P0–P6 阶段、报文字节布局与验收矩阵见：

- `docs/CT117E-CAN节点-源码调研与实施计划.md`

## 边界

- 本目录只做 **CAN 应用**，不再回改 `ct117e_board_test` 的基础驱动定位。
- 基础驱动的引脚、LCD 分行、LED 锁存、ADC 映射以 `ct117e_board_test/README.md` 为准。
- 启用 CAN 会牺牲 USB CDC；二者不能同时使用 PA11/PA12。

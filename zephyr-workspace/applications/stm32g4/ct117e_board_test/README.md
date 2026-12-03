# ct117e_board_test — CT117E-M4 竞赛板板载外设验收

STM32G431 竞赛板（CT117E-M4）的板载外设逐项点亮与验收：LCD、按键、LED、ADC、
I2C（EEPROM）、SPI NOR Flash、USB CDC；CAN 节点方案见随仓文档（待迁入）。

| 项 | 值 |
|---|---|
| 硬件 | `nucleo_g431rb` 板目标 + `boards/nucleo_g431rb.overlay`（CT117E 引脚映射） |
| 已覆盖外设 | LCD（`lcd_ct117e`）、keys、leds、ADC scan、I2C、SPI NOR、USB CDC |
| 实测 | **未记录**：各外设的上板结果只在 `docs/` 里的方案与截图中，未整理成本仓验收表 |
| 版本 | 0.1.0（`VERSION`），仓 tag `v0.1.0` |

## 构建

```powershell
west build -p always -d build\ct117e -b nucleo_g431rb applications\stm32g4\ct117e_board_test
```

## 烧录

DAP-Link + OpenOCD（`west flash -d build\ct117e`，runner 按本机 `kharon-ide` 配置）。

## 文档（待迁入本仓 `docs/`）

现在散在工作区根目录：

- `docs/CT117E-硬件引脚总表.md`
- `docs/CT117E-板载驱动验收计划.md`
- `docs/CT117E-CAN节点-验收与简历方案.md`
- 截图与裁图脚本（`ct117e_*.png`、`crop_*.py`、`extract_*.py`）

按 `ARCHITECTURE.md` §5，证据应随项目走：迁入后本仓 `docs/` 即自包含，根目录只留指针。

## 边界

- USB CDC 与 FDCAN1 共用 PA11/PA12，二者不能同时开（`prj.conf` 里有说明）。
- `CONFIG_LOG=n`：板测阶段只看 `printk`，日志系统关掉以省 ROM/RAM。

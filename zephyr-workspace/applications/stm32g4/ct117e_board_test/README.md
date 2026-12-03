# ct117e_board_test — CT117E-M4 板载基础驱动

STM32G431RBT6（4T Tech CT117E-M4）的板载外设基础驱动与验收工程。目标是把板子本身先跑通：LCD、按键、LED、ADC 电压采集、频率捕获、I2C EEPROM/数字电位器、SPI NOR、USB CDC。

| 项 | 值 |
|---|---|
| 硬件 | `nucleo_g431rb` 板目标 + `boards/nucleo_g431rb.overlay`（CT117E 引脚映射） |
| 已覆盖 | LCD（`lcd_ct117e`）、keys、leds、ADC scan、频率捕获、I2C、SPI NOR、USB CDC |
| 实板状态 | LCD、按键、LED、ADC、频率捕获已上板验证；NOR 当前按设计跳过；USB CDC 描述符正常 |
| 版本 | 0.1.0（`VERSION`），仓 tag `v0.1.0` |

## 当前实板状态

| 外设 | 实测/说明 |
|---|---|
| LCD | 320×240，16 bit 8080 并口，控制器 ID `0x1325`；按行局部刷新 |
| 按键 | B1–B4 = PB0/PB1/PB2/PA0，10 kΩ 上拉、低有效，已做 20 ms 消抖 |
| LED | LD1–LD8 经 U1 74LS573 锁存；D0–D7=PC8–PC15，LE=PD2；`GPIOC IDR=0x0000FF00`，当前全灭 |
| ADC | R38→PB12→ADC1_IN11；R37→PB15→ADC2_IN15；两路电压采集，当前实测 `3300/3300 mV` |
| 频率 | R39→PB4→TIM16_CH1；R40→PA15→TIM2_CH1；1 MHz 时基输入捕获 |
| I2C | PB6=SCL / PB7=SDA，AT24C02 @0x50、MCP4017 @0x2f |
| SPI NOR | 当前 `NOR SKIP OFF`。SPI2 主动 `disabled`，避免 PB12–PB15 被重新配成 AF、抢走两路 ADC |
| USB CDC | PA11/PA12，J13/J14 短接；CDC 描述符正常，串口转发未验收 |

> NOR 要真正读写，需要同时满足：`&spi2 status="okay"`、J11/J12/J15 跳到 2-3（SPI 侧）、U9 已焊。此时 PB12/PB15 不能再做 ADC，二者互斥。

## 构建

在 `zephyr-workspace` 下执行：

```powershell
west build -p always -d build\ct117e_board_test -b nucleo_g431rb applications\stm32g4\ct117e_board_test
```

## 烧录

DAP-Link + OpenOCD：

```powershell
openocd -f interface/cmsis-dap.cfg -f target/stm32g4x.cfg `
  -c "adapter speed 1000" `
  -c "program build/ct117e_board_test/zephyr/zephyr.hex verify reset exit"
```

## 代码入口

| 文件 | 职责 |
|---|---|
| `src/main.c` | 三页 LCD 主循环：概览 / ADC+频率 / 按键+状态 |
| `src/lcd_ct117e.c` | 16 位 8080 并口 LCD，局部刷新 |
| `src/keys.c` | 四键扫描与消抖 |
| `src/leds.c` | 74LS573 整端口写 + PD2 锁存脉冲 |
| `src/adc_scan.c` | PB12/PB15 两路 ADC |
| `src/freq_capture.c` | TIM2/TIM16 输入捕获 |
| `src/i2c_test.c` | AT24C02 / MCP4017 |
| `src/spi_nor_test.c` | JEDEC SPI NOR 探测；SPI2 关闭时返回 `-ENODEV` |
| `src/usb_cdc_test.c` | USB CDC 回环测试 |
| `src/ct117e_pins.h` | CT117E 引脚总表 |

## 文档

- `docs/CT117E-硬件引脚总表.md`
- `docs/CT117E-板载驱动验收计划.md`
- `docs/CT117E-实板验收记录.md`

## 边界

- `CONFIG_LOG=n`：板测阶段只看 `printk`，日志系统关闭以省 ROM/RAM。
- USB CDC 使用 PA11/PA12，J13/J14 短接；复用这两个脚前必须先断开跳线并关闭 USB 设备栈。
- SPI2 关闭是刻意的：保住 PB12/PB15 两路模拟输入；代价是 NOR 不参与本轮验收。
- 所有外设共享同一条 8080 LCD 总线，改 PC8–PC15 后必须重新给 PD2 锁存脉冲，LED 才会更新。

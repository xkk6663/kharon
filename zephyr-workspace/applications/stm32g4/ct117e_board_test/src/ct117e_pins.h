#pragma once

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>

/*
 * CT117E-M4 (4T Tech, STM32G431RB) board pin map.
 * Source: SCH_CT117E_M4_V1.2.pdf (2023-08-30).
 *
 * LCD 16-bit 8080:  PC0..PC15 data, PB5 WR, PB8 RS, PB9 CS, PA8 RD
 * LED latch 74LS573: D0..D7 = PC8..PC15, LE = PD2, OE tied to GND
 * Keys: B1=PB0, B2=PB1, B3=PB2, B4=PA0 (10k pull-up, active low)
 * I2C: SCL=PB6, SDA=PB7 (bit-banged), U2 M24C02 @0x50, U3 MCP4017 @0x2f
 * SPI NOR: CS=PB12, CLK=PB13, MISO=PB14, MOSI=PB15 (U9)
 * USART1: TX=PA9, RX=PA10 (on-board DAP Link)
 * USB FS: DM=PA11, DP=PA12 (CN5); same pins as FDCAN1
 */

#define CT117E_LCD_DATA_GPIOS \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 0,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 1,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 2,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 3,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 4,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 5,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 6,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 7,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 8,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 9,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 10, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 11, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 12, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 13, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 14, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 15, .dt_flags = GPIO_ACTIVE_HIGH }

#define CT117E_LCD_WR_GPIO  { .port = DEVICE_DT_GET(DT_NODELABEL(gpiob)), .pin = 5,  .dt_flags = GPIO_ACTIVE_LOW }
#define CT117E_LCD_RS_GPIO  { .port = DEVICE_DT_GET(DT_NODELABEL(gpiob)), .pin = 8,  .dt_flags = GPIO_ACTIVE_HIGH }
#define CT117E_LCD_CS_GPIO  { .port = DEVICE_DT_GET(DT_NODELABEL(gpiob)), .pin = 9,  .dt_flags = GPIO_ACTIVE_LOW }
#define CT117E_LCD_RD_GPIO  { .port = DEVICE_DT_GET(DT_NODELABEL(gpioa)), .pin = 8,  .dt_flags = GPIO_ACTIVE_LOW }

#define CT117E_LED_DATA_GPIOS \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 8,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 9,  .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 10, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 11, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 12, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 13, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 14, .dt_flags = GPIO_ACTIVE_HIGH }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioc)), .pin = 15, .dt_flags = GPIO_ACTIVE_HIGH }

#define CT117E_LED_LE_GPIO  { .port = DEVICE_DT_GET(DT_NODELABEL(gpiod)), .pin = 2,  .dt_flags = GPIO_ACTIVE_HIGH }

#define CT117E_KEY_GPIOS \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpiob)), .pin = 0, .dt_flags = GPIO_PULL_UP }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpiob)), .pin = 1, .dt_flags = GPIO_PULL_UP }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpiob)), .pin = 2, .dt_flags = GPIO_PULL_UP }, \
	{ .port = DEVICE_DT_GET(DT_NODELABEL(gpioa)), .pin = 0, .dt_flags = GPIO_PULL_UP }

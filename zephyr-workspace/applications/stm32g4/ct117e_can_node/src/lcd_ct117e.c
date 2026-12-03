/*
 * CT117E-M4 16-bit 8080 parallel LCD driver for Zephyr.
 *
 * Pins (from SCH_CT117E_M4_V1.2.pdf / BSP LCD_Driver):
 *   data: PC0..PC15
 *   WR:   PB5 (active low)
 *   RS:   PB8 (0=command, 1=data)
 *   CS:   PB9 (active low)
 *   RD:   PA8 (active low)
 *
 * Controller: UC8230S or ILI9325/ILI9328 (auto-detect via reg 0).
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>

#include "lcd_ct117e.h"
#include "ct117e_font.h"
#include "ct117e_pins.h"

static const struct gpio_dt_spec data_gpios[] = {
	CT117E_LCD_DATA_GPIOS
};

static const struct gpio_dt_spec lcd_wr = CT117E_LCD_WR_GPIO;
static const struct gpio_dt_spec lcd_rs = CT117E_LCD_RS_GPIO;
static const struct gpio_dt_spec lcd_cs = CT117E_LCD_CS_GPIO;
static const struct gpio_dt_spec lcd_rd = CT117E_LCD_RD_GPIO;

static const struct device *data_port;
static const struct device *ctrl_portb;
static const struct device *ctrl_porta;
static gpio_port_pins_t data_mask;
static gpio_port_pins_t wr_mask;
static gpio_port_pins_t rs_mask;
static gpio_port_pins_t cs_mask;
static gpio_port_pins_t rd_mask;
static uint16_t text_color = LCD_BLACK;
static uint16_t back_color = LCD_WHITE;
static uint16_t lcd_id;
static bool lcd_ready;

/* The 8080 bus is fast enough that per-pixel GPIO calls dominate the frame
 * time. Use raw port writes for the control lines and only insert a short
 * setup delay; this takes a full 320x240 clear from seconds to milliseconds.
 */
static inline void pb_write(gpio_port_pins_t mask, gpio_port_pins_t value)
{
	gpio_port_set_masked_raw(ctrl_portb, mask, value);
}

static inline void pa_write(gpio_port_pins_t mask, gpio_port_pins_t value)
{
	gpio_port_set_masked_raw(ctrl_porta, mask, value);
}

static inline void bus_delay(void)
{
	for (volatile int i = 0; i < 10; i++) {
		__NOP();
	}
}

static void data_bus_write(uint16_t value)
{
	gpio_port_set_masked_raw(data_port, data_mask, value);
}

static uint16_t data_bus_read(void)
{
	gpio_port_value_t value = 0;

	(void)gpio_port_get_raw(data_port, &value);
	return (uint16_t)(value & data_mask);
}

static void data_bus_output(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(data_gpios); i++) {
		(void)gpio_pin_configure_dt(&data_gpios[i], GPIO_OUTPUT);
	}
}

static void data_bus_input(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(data_gpios); i++) {
		(void)gpio_pin_configure_dt(&data_gpios[i], GPIO_INPUT);
	}
}

static void wr_pulse(void)
{
	/* Idle high, active-low pulse; the controller latches on the rising edge. */
	pb_write(wr_mask, 0);
	bus_delay();
	pb_write(wr_mask, wr_mask);
	bus_delay();
}

static void lcd_write_reg(uint8_t reg, uint16_t value)
{
	pb_write(cs_mask, 0);       /* assert CS (active low) */
	pb_write(rs_mask, 0);       /* command */
	data_bus_write(reg);
	wr_pulse();

	pb_write(rs_mask, rs_mask); /* data */
	data_bus_write(value);
	wr_pulse();
	pb_write(cs_mask, cs_mask); /* deassert CS */
}

static uint16_t lcd_read_reg(uint8_t reg)
{
	uint16_t value;

	pb_write(cs_mask, 0);
	pb_write(rs_mask, 0);
	data_bus_write(reg);
	wr_pulse();

	pb_write(rs_mask, rs_mask);
	data_bus_input();
	pa_write(rd_mask, 0);       /* assert RD (active low) */
	bus_delay();
	value = data_bus_read();
	pa_write(rd_mask, rd_mask);
	data_bus_output();
	pb_write(cs_mask, cs_mask);

	return value;
}

static void lcd_write_ram_prepare(void)
{
	pb_write(cs_mask, 0);
	pb_write(rs_mask, 0);
	data_bus_write(0x22); /* R34: GRAM write */
	wr_pulse();
	pb_write(rs_mask, rs_mask);
}

static void lcd_write_ram(uint16_t color)
{
	data_bus_write(color);
	wr_pulse();
}

static void lcd_write_ram_end(void)
{
	pb_write(cs_mask, cs_mask);
}

static void lcd_set_cursor(uint8_t x, uint16_t y)
{
	lcd_write_reg(0x20, x); /* R32 horizontal */
	lcd_write_reg(0x21, y); /* R33 vertical */
}

static void reg_8230_init(void)
{
	lcd_write_reg(0x0000, 0x0001);
	k_msleep(50);
	lcd_write_reg(0x0001, 0x0000);
	lcd_write_reg(0x0010, 0x1790);
	lcd_write_reg(0x0060, 0x2700);
	lcd_write_reg(0x0061, 0x0001);
	lcd_write_reg(0x0046, 0x0002);
	lcd_write_reg(0x0013, 0x8010);
	lcd_write_reg(0x0012, 0x80FE);
	lcd_write_reg(0x0002, 0x0500);
	lcd_write_reg(0x0003, 0x1030);

	lcd_write_reg(0x0030, 0x0303);
	lcd_write_reg(0x0031, 0x0303);
	lcd_write_reg(0x0032, 0x0303);
	lcd_write_reg(0x0033, 0x0300);
	lcd_write_reg(0x0034, 0x0003);
	lcd_write_reg(0x0035, 0x0303);
	lcd_write_reg(0x0036, 0x0014);
	lcd_write_reg(0x0037, 0x0303);
	lcd_write_reg(0x0038, 0x0303);
	lcd_write_reg(0x0039, 0x0303);
	lcd_write_reg(0x003A, 0x0300);
	lcd_write_reg(0x003B, 0x0003);
	lcd_write_reg(0x003C, 0x0303);
	lcd_write_reg(0x003D, 0x1400);

	lcd_write_reg(0x0092, 0x0200);
	lcd_write_reg(0x0093, 0x0303);
	lcd_write_reg(0x0090, 0x080D);
	lcd_write_reg(0x0003, 0x1018);
	lcd_write_reg(0x0007, 0x0173);
}

static void reg_932x_init(void)
{
	lcd_write_reg(0xE3, 0x3008);
	lcd_write_reg(0xE7, 0x0012);
	lcd_write_reg(0xEF, 0x1231);
	lcd_write_reg(0x01, 0x0000);
	lcd_write_reg(0x02, 0x0700);
	lcd_write_reg(0x03, 0x1030);
	lcd_write_reg(0x04, 0x0000);
	lcd_write_reg(0x08, 0x0207);
	lcd_write_reg(0x09, 0x0000);
	lcd_write_reg(0x0A, 0x0000);
	lcd_write_reg(0x0C, 0x0000);
	lcd_write_reg(0x0D, 0x0000);
	lcd_write_reg(0x0F, 0x0000);

	lcd_write_reg(0x10, 0x0000);
	lcd_write_reg(0x11, 0x0007);
	lcd_write_reg(0x12, 0x0000);
	lcd_write_reg(0x13, 0x0000);
	k_msleep(200);
	lcd_write_reg(0x10, 0x1690);
	lcd_write_reg(0x11, 0x0227);
	k_msleep(50);
	lcd_write_reg(0x12, 0x001D);
	k_msleep(50);
	lcd_write_reg(0x13, 0x0800);
	lcd_write_reg(0x29, 0x0014);
	lcd_write_reg(0x2B, 0x000B);
	k_msleep(50);
	lcd_write_reg(0x20, 0x0000);
	lcd_write_reg(0x21, 0x0000);

	lcd_write_reg(0x30, 0x0007);
	lcd_write_reg(0x31, 0x0707);
	lcd_write_reg(0x32, 0x0006);
	lcd_write_reg(0x35, 0x0704);
	lcd_write_reg(0x36, 0x1F04);
	lcd_write_reg(0x37, 0x0004);
	lcd_write_reg(0x38, 0x0000);
	lcd_write_reg(0x39, 0x0706);
	lcd_write_reg(0x3C, 0x0701);
	lcd_write_reg(0x3D, 0x000F);

	lcd_write_reg(0x50, 0x0000);
	lcd_write_reg(0x51, 0x00EF);
	lcd_write_reg(0x52, 0x0000);
	lcd_write_reg(0x53, 0x013F);
	lcd_write_reg(0x60, 0x2700);
	lcd_write_reg(0x61, 0x0001);
	lcd_write_reg(0x6A, 0x0000);

	lcd_write_reg(0x80, 0x0000);
	lcd_write_reg(0x81, 0x0000);
	lcd_write_reg(0x82, 0x0000);
	lcd_write_reg(0x83, 0x0000);
	lcd_write_reg(0x84, 0x0000);
	lcd_write_reg(0x85, 0x0000);

	lcd_write_reg(0x90, 0x0010);
	lcd_write_reg(0x92, 0x0000);
	lcd_write_reg(0x93, 0x0003);
	lcd_write_reg(0x95, 0x0110);
	lcd_write_reg(0x97, 0x0000);
	lcd_write_reg(0x98, 0x0000);
	lcd_write_reg(0x03, 0x1018);
	lcd_write_reg(0x07, 0x0173);
}

int lcd_init(void)
{
	if (!device_is_ready(data_gpios[0].port) ||
	    !device_is_ready(lcd_wr.port) ||
	    !device_is_ready(lcd_rs.port) ||
	    !device_is_ready(lcd_cs.port) ||
	    !device_is_ready(lcd_rd.port)) {
		return -ENODEV;
	}

	data_port = data_gpios[0].port;
	data_mask = 0;
	for (size_t i = 0; i < ARRAY_SIZE(data_gpios); i++) {
		data_mask |= BIT(data_gpios[i].pin);
	}

	ctrl_portb = lcd_wr.port;
	ctrl_porta = lcd_rd.port;
	wr_mask = BIT(lcd_wr.pin);
	rs_mask = BIT(lcd_rs.pin);
	cs_mask = BIT(lcd_cs.pin);
	rd_mask = BIT(lcd_rd.pin);

	for (size_t i = 0; i < ARRAY_SIZE(data_gpios); i++) {
		(void)gpio_pin_configure_dt(&data_gpios[i], GPIO_OUTPUT);
	}

	(void)gpio_pin_configure_dt(&lcd_wr, GPIO_OUTPUT);
	(void)gpio_pin_configure_dt(&lcd_rs, GPIO_OUTPUT);
	(void)gpio_pin_configure_dt(&lcd_cs, GPIO_OUTPUT);
	(void)gpio_pin_configure_dt(&lcd_rd, GPIO_OUTPUT);

	/* Physical idle levels: CS high, RS low, WR high, RD high. */
	pb_write(cs_mask | wr_mask, cs_mask | wr_mask);
	pb_write(rs_mask, 0);
	pa_write(rd_mask, rd_mask);

	data_bus_output();
	lcd_ready = true;

	lcd_id = lcd_read_reg(0x00);
	printk("[lcd] controller id=0x%04x\n", lcd_id);

	if (lcd_id == 0x8230) {
		reg_8230_init();
	} else {
		reg_932x_init();
	}

	return 0;
}

uint16_t lcd_get_id(void)
{
	return lcd_id;
}

void lcd_set_text_color(uint16_t color)
{
	text_color = color;
}

void lcd_set_back_color(uint16_t color)
{
	back_color = color;
}

void lcd_clear(uint16_t color)
{
	if (!lcd_ready) {
		return;
	}

	lcd_set_cursor(0x00, 0x0000);
	lcd_write_ram_prepare();
	for (uint32_t i = 0; i < 76800U; i++) {
		lcd_write_ram(color);
	}
	lcd_write_ram_end();
}

void lcd_display_char(uint8_t line, uint16_t column, char ascii)
{
	if (!lcd_ready || ascii < 32 || ascii > 126) {
		return;
	}

	const uint16_t *c = &ASCII_Table[(ascii - 32) * 24];
	/* line is a text row 0..7; the panel's X address advances 24 px per row
	 * (same as the official BSP: Line0=0, Line1=24, ... Line7=168).
	 */
	uint8_t x = (uint8_t)(line * 24U);

	for (uint32_t row = 0; row < 24U; row++) {
		lcd_set_cursor(x, column);
		lcd_write_ram_prepare();
		for (uint32_t bit = 0; bit < 16U; bit++) {
			lcd_write_ram((c[row] & BIT(bit)) ? text_color : back_color);
		}
		lcd_write_ram_end();
		x++;
	}
}

void lcd_display_string_line(uint8_t line, const char *str)
{
	uint16_t column = 319;
	uint32_t i = 0;

	while (*str && i < 20U) {
		lcd_display_char(line, column, *str);
		column -= 16;
		str++;
		i++;
	}
}

void lcd_clear_line(uint8_t line)
{
	lcd_display_string_line(line, "                    ");
}

#include <zephyr/kernel.h>
#include <stdio.h>
#include <string.h>

#include "lcd_ct117e.h"
#include "keys.h"
#include "leds.h"
#include "adc_scan.h"
#include "i2c_test.h"
#include "spi_nor_test.h"
#include "usb_cdc_test.h"

enum test_status {
	ST_PASS,
	ST_FAIL,
	ST_READY,
	ST_SKIP,
};

struct test_item {
	const char *name;
	enum test_status status;
	char detail[12];
};

static struct test_item items[7] = {
	{ "LCD",    ST_FAIL, "" },
	{ "KEY",    ST_READY, "0/4" },
	{ "LED",    ST_READY, "LD1-8" },
	{ "ADC",    ST_FAIL, "" },
	{ "EEPROM", ST_FAIL, "" },
	{ "NOR",    ST_FAIL, "" },
	{ "USB",    ST_READY, "CDC" },
};

static uint8_t eeprom_data[4];
static uint8_t key_seen;
static uint8_t page;
static bool mcp_ok;
static char line_buf[24];
volatile uint32_t g_loop_count;
volatile int32_t g_adc_mv[3];
static uint8_t mcp_wiper = 63;

/* Only touch the panel when the line text or colour actually changes.  A full
 * redraw every loop is what made the display look like it was scanning from
 * top to bottom (and starved the key scan at the same time).
 */
static char line_cache[8][24];
static uint16_t color_cache[8];
static bool cache_valid[8];

static void lcd_cache_invalidate(void)
{
	memset(cache_valid, 0, sizeof(cache_valid));
}

static const char *status_text(enum test_status st)
{
	switch (st) {
	case ST_PASS:  return "PASS";
	case ST_FAIL:  return "FAIL";
	case ST_READY: return "READY";
	default:       return "SKIP";
	}
}

static uint16_t status_color(enum test_status st)
{
	switch (st) {
	case ST_PASS:  return LCD_GREEN;
	case ST_FAIL:  return LCD_RED;
	case ST_READY: return LCD_YELLOW;
	default:       return LCD_GREY;
	}
}

static void lcd_line(uint8_t line, const char *text, uint16_t color)
{
	if (line >= 8U) {
		return;
	}
	if (cache_valid[line] && color_cache[line] == color &&
	    strcmp(line_cache[line], text) == 0) {
		return;
	}

	lcd_set_text_color(color);
	lcd_clear_line(line);
	lcd_display_string_line(line, text);

	strncpy(line_cache[line], text, sizeof(line_cache[line]) - 1U);
	line_cache[line][sizeof(line_cache[line]) - 1U] = '\0';
	color_cache[line] = color;
	cache_valid[line] = true;
}

static void format_adc(char *out, size_t out_len, uint8_t idx, int32_t mv)
{
	static const char *const labels[3] = { "AO1", "AO2", "AO3" };
	char bar[9];
	uint8_t bars = 0;

	if (mv < 0) {
		snprintf(out, out_len, "%-3s ---  --------", labels[idx]);
		return;
	}

	bars = (uint8_t)((mv * 8 + (3300 / 2)) / 3300);
	if (bars > 8U) {
		bars = 8U;
	}
	for (uint8_t i = 0; i < 8U; i++) {
		bar[i] = (i < bars) ? '#' : '-';
	}
	bar[8] = '\0';

	snprintf(out, out_len, "%-3s %d.%dV %s",
		 labels[idx], (int)(mv / 1000),
		 (int)((mv % 1000) / 100), bar);
}

static void format_dig(char *out, size_t out_len, uint8_t wiper)
{
	char bar[9];
	uint8_t bars = (uint8_t)(((uint32_t)wiper * 8U + 63U) / 127U);

	if (bars > 8U) {
		bars = 8U;
	}
	for (uint8_t i = 0; i < 8U; i++) {
		bar[i] = (i < bars) ? '#' : '-';
	}
	bar[8] = '\0';

	snprintf(out, out_len, "DIG %03u/127 %s", (unsigned)wiper, bar);
}

static void render_adc(const int32_t *mv)
{
	char buf[24];

	lcd_line(0, "AO 3CH + DIG POT", LCD_WHITE);

	for (uint8_t i = 0; i < 3U; i++) {
		format_adc(buf, sizeof(buf), i, mv[i]);
		lcd_line((uint8_t)(i + 1U), buf,
			 mv[i] < 0 ? LCD_RED : LCD_CYAN);
	}

	format_dig(buf, sizeof(buf), mcp_wiper);
	lcd_line(4, buf, mcp_ok ? LCD_GREEN : LCD_RED);

	lcd_line(5, "AO1 PB12  AO2 PB15", LCD_GREY);
	lcd_line(6, "AO3 PB14  J11/12/15", LCD_GREY);
	lcd_line(7, "J11/12/15 1-2 = AO", LCD_GREY);
}

static void render_summary(void)
{
	lcd_line(0, "CT117E DRIVER TEST", LCD_WHITE);

	for (uint8_t i = 0; i < 7; i++) {
		snprintf(line_buf, sizeof(line_buf), "%-5s %-5s %s",
			 items[i].name, status_text(items[i].status),
			 items[i].detail);
		lcd_line(i + 1, line_buf, status_color(items[i].status));
	}
}

static void render_lcd_key_led(uint8_t keys)
{
	uint16_t id = lcd_get_id();

	lcd_line(0, "LCD / KEY / LED", LCD_WHITE);
	snprintf(line_buf, sizeof(line_buf), "LCD ID: %04X", id);
	lcd_line(1, line_buf, items[0].status == ST_PASS ? LCD_GREEN : LCD_RED);

	snprintf(line_buf, sizeof(line_buf), "KEY: %c%c%c%c",
		 (keys & KEY_B1) ? '1' : '-',
		 (keys & KEY_B2) ? '2' : '-',
		 (keys & KEY_B3) ? '3' : '-',
		 (keys & KEY_B4) ? '4' : '-');
	lcd_line(2, line_buf, LCD_CYAN);

	snprintf(line_buf, sizeof(line_buf), "SEEN: %X  B1<P B2>N", key_seen);
	lcd_line(3, line_buf, LCD_WHITE);

	snprintf(line_buf, sizeof(line_buf), "LED: %02X", keys);
	lcd_line(4, line_buf, LCD_YELLOW);

	lcd_line(5, "LD1..LD8 = PC8..15", LCD_GREY);
	lcd_line(6, "LE = PD2  74LS573", LCD_GREY);
	lcd_line(7, "PRESS B1..B4 TO TEST", LCD_CYAN);
}

static void render_i2c_spi(void)
{
	lcd_line(0, "I2C / SPI NOR", LCD_WHITE);

	snprintf(line_buf, sizeof(line_buf), "EEP %02X %02X %02X %02X",
		 eeprom_data[0], eeprom_data[1], eeprom_data[2], eeprom_data[3]);
	lcd_line(1, line_buf, items[4].status == ST_PASS ? LCD_GREEN : LCD_RED);

	lcd_line(2, "MCP4017 @2F W=63", mcp_ok ? LCD_GREEN : LCD_RED);
	lcd_line(3, "AT24C02 @50 WC=0", LCD_GREY);

	snprintf(line_buf, sizeof(line_buf), "NOR JEDEC %s", items[5].detail);
	lcd_line(4, line_buf, status_color(items[5].status));
	lcd_line(5, "CS PB12 CLK PB13", LCD_GREY);
	lcd_line(6, "MISO PB14 MOSI PB15", LCD_GREY);
	lcd_line(7, "B1<P B2>N", LCD_WHITE);
}

static void render_info(void)
{
	lcd_line(0, "BOARD TEST INFO", LCD_WHITE);
	lcd_line(1, "MCU STM32G431RBT6", LCD_GREY);
	lcd_line(2, "HSE 24MHz PLL 170MHz", LCD_GREY);
	lcd_line(3, "LCD 320x240 16BIT", LCD_GREY);
	lcd_line(4, "LOG USART1 115200", LCD_GREY);
	lcd_line(5, "B1/PREV   B2/NEXT", LCD_CYAN);
	lcd_line(6, "B3/RESCAN B4/LED", LCD_CYAN);
	lcd_line(7, "CAN: PA11/PA12", LCD_YELLOW);
}

static void render_page(uint8_t page_no, uint8_t keys, const int32_t *mv)
{
	switch (page_no) {
	case 0: render_summary(); break;
	case 1: render_lcd_key_led(keys); break;
	case 2: render_adc(mv); break;
	case 3: render_i2c_spi(); break;
	default: render_info(); break;
	}
}

static void run_static_tests(void)
{
	uint32_t jedec = 0;

	items[3].status = ST_FAIL;
	items[4].status = ST_FAIL;
	items[5].status = ST_FAIL;
	mcp_ok = false;

	items[0].status = ST_FAIL;
	items[0].detail[0] = '\0';
	uint16_t id = lcd_get_id();
	if (id != 0U && id != 0xFFFFU) {
		items[0].status = ST_PASS;
		snprintf(items[0].detail, sizeof(items[0].detail), "%04X", id);
	}

	if (adc_scan_init() == 0) {
		items[3].status = ST_PASS;
		snprintf(items[3].detail, sizeof(items[3].detail), "3CH+DIG");
	}

	if (eeprom_board_test(eeprom_data, sizeof(eeprom_data)) == 0) {
		items[4].status = ST_PASS;
		snprintf(items[4].detail, sizeof(items[4].detail), "0x50");
	}

	mcp_ok = (mcp4017_board_test() == 0);

	if (spi_nor_test(&jedec) == 0) {
		items[5].status = ST_PASS;
		snprintf(items[5].detail, sizeof(items[5].detail), "%06X", jedec);
	} else if (jedec == 0xFFFFFFU) {
		/* V1.1 does not populate U9; V1.2 should return a real JEDEC ID.
		 * Keep it SKIP rather than FAIL so the summary reflects an absent
		 * optional part instead of a broken driver.
		 */
		items[5].status = ST_SKIP;
		snprintf(items[5].detail, sizeof(items[5].detail), "FF");
	}
}

int main(void)
{
	int32_t mv[3] = {0};
	uint8_t prev_keys = 0;
	int usb_ok;

	printk("\n*** CT117E-M4 driver acceptance (STM32G431RB, Zephyr) ***\n");

	if (lcd_init() < 0) {
		printk("[main] LCD init failed\n");
	}

	lcd_set_text_color(LCD_WHITE);
	lcd_set_back_color(LCD_BLACK);
	lcd_clear(LCD_BLACK);

	keys_init();
	leds_init();
	leds_set(0xAA);
	k_msleep(150);
	leds_set(0x55);
	k_msleep(150);
	leds_set(0x00);
	items[2].status = ST_PASS;

	run_static_tests();

	usb_ok = (usb_cdc_init() == 0);
	items[6].status = usb_ok ? ST_READY : ST_FAIL;
	snprintf(items[6].detail, sizeof(items[6].detail), "%s",
		 usb_ok ? "CDC" : "NO");

	printk("[main] lcd=%s adc=%s eeprom=%s nor=%s usb=%s\n",
	       status_text(items[0].status), status_text(items[3].status),
	       status_text(items[4].status), status_text(items[5].status),
	       status_text(items[6].status));

	for (uint8_t i = 0; i < 3; i++) {
		if (adc_scan_read_mv(i, &mv[i]) < 0) {
			mv[i] = -1;
		}
	}

	while (1) {
		g_loop_count++;
		uint8_t keys = keys_scan();

		key_seen |= keys;
		if (key_seen == 0x0FU && items[1].status != ST_PASS) {
			items[1].status = ST_PASS;
			snprintf(items[1].detail, sizeof(items[1].detail), "4/4");
		} else if (items[1].status == ST_READY) {
			snprintf(items[1].detail, sizeof(items[1].detail), "%u/4",
				 (unsigned)__builtin_popcount(key_seen));
		}

		if ((keys & KEY_B1) && !(prev_keys & KEY_B1)) {
			page = (page == 0U) ? 4U : page - 1U;
			lcd_cache_invalidate();
		}
		if ((keys & KEY_B2) && !(prev_keys & KEY_B2)) {
			page = (page + 1U) % 5U;
			lcd_cache_invalidate();
		}
		if ((keys & KEY_B3) && !(prev_keys & KEY_B3)) {
			run_static_tests();
			lcd_cache_invalidate();
		}
		if ((keys & KEY_B4) && !(prev_keys & KEY_B4)) {
			leds_set(0xAA);
			k_msleep(100);
			leds_set(0x55);
			k_msleep(100);
		}

		prev_keys = keys;

		for (uint8_t i = 0; i < 3; i++) {
			if (adc_scan_read_mv(i, &mv[i]) < 0) {
				mv[i] = -1;
			}
			g_adc_mv[i] = mv[i];
		}

		leds_set(keys);
		usb_cdc_task();

		render_page(page, keys, mv);

		printk("[tele] t=%u page=%u keys=%u seen=%u AO1=%d AO2=%d AO3=%d DIG=%u\n",
		       (unsigned)k_uptime_get_32(),
		       (unsigned)page, (unsigned)keys, (unsigned)key_seen,
		       (int)mv[0], (int)mv[1], (int)mv[2], (unsigned)mcp_wiper);

		k_msleep(20);
	}

	return 0;
}

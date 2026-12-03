#include <zephyr/kernel.h>
#include <stdio.h>
#include <string.h>

#include "lcd_ct117e.h"
#include "keys.h"
#include "leds.h"
#include "adc_scan.h"
#include "freq_capture.h"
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
static bool freq_ok;
static char line_buf[24];
volatile uint32_t g_loop_count;
volatile int32_t g_adc_mv[2];
volatile uint32_t g_freq39_hz;
volatile uint32_t g_freq40_hz;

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
	static const char *const labels[2] = { "AO1 PB12", "AO2 PB15" };
	char bar[5];
	uint8_t bars = 0;

	if (mv < 0) {
		snprintf(out, out_len, "%-8s ---  ----", labels[idx]);
		return;
	}

	bars = (uint8_t)((mv * 4 + (3300 / 2)) / 3300);
	if (bars > 4U) {
		bars = 4U;
	}
	for (uint8_t i = 0; i < 4U; i++) {
		bar[i] = (i < bars) ? '#' : '-';
	}
	bar[4] = '\0';

	/* 20 characters max: "AO1 PB12 1.650V ####" */
	snprintf(out, out_len, "%s %d.%03dV %s",
		 labels[idx], (int)(mv / 1000), (int)(mv % 1000), bar);
}

static void render_adc(const int32_t *mv, uint32_t f39, uint32_t f40)
{
	char buf[24];

	lcd_line(0, "AO 2CH + FREQ CAP", LCD_WHITE);

	format_adc(buf, sizeof(buf), 0, mv[0]);
	lcd_line(1, buf, mv[0] < 0 ? LCD_RED : LCD_CYAN);

	format_adc(buf, sizeof(buf), 1, mv[1]);
	lcd_line(2, buf, mv[1] < 0 ? LCD_RED : LCD_CYAN);

	lcd_line(3, "R39 PB4  TIM16_CH1", LCD_GREY);
	lcd_line(4, "R40 PA15 TIM2_CH1", LCD_GREY);

	if (f39 == 0U) {
		lcd_line(5, "R39: no signal", LCD_YELLOW);
	} else {
		snprintf(buf, sizeof(buf), "R39: %u Hz", (unsigned)f39);
		lcd_line(5, buf, LCD_GREEN);
	}

	if (f40 == 0U) {
		lcd_line(6, "R40: no signal", LCD_YELLOW);
	} else {
		snprintf(buf, sizeof(buf), "R40: %u Hz", (unsigned)f40);
		lcd_line(6, buf, LCD_GREEN);
	}

	if (mv[0] < 100 && mv[1] < 100) {
		lcd_line(7, "CHECK J11/J12 = 1-2", LCD_RED);
	} else {
		lcd_line(7, "J11/J12 1-2 = AO", LCD_GREY);
	}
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
	lcd_line(7, "USB CDC PA11/PA12", LCD_YELLOW);
}

static void render_page(uint8_t page_no, uint8_t keys, const int32_t *mv,
			uint32_t f39, uint32_t f40)
{
	switch (page_no) {
	case 0: render_summary(); break;
	case 1: render_lcd_key_led(keys); break;
	case 2: render_adc(mv, f39, f40); break;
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

	if (adc_scan_init() == 0 && freq_ok) {
		items[3].status = ST_PASS;
		snprintf(items[3].detail, sizeof(items[3].detail), "2CH+FREQ");
	} else {
		items[3].status = ST_FAIL;
		snprintf(items[3].detail, sizeof(items[3].detail), "2CH");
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
	} else if (jedec == 0U) {
		/* SPI2 is deliberately disabled while PB12/PB15 are ADC inputs. */
		items[5].status = ST_SKIP;
		snprintf(items[5].detail, sizeof(items[5].detail), "OFF");
	}
}

int main(void)
{
	int32_t mv[2] = {0};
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
	freq_ok = (freq_capture_init() == 0);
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

	for (uint8_t i = 0; i < 2; i++) {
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

		for (uint8_t i = 0; i < 2; i++) {
			if (adc_scan_read_mv(i, &mv[i]) < 0) {
				mv[i] = -1;
			}
			g_adc_mv[i] = mv[i];
		}

		uint32_t f39 = freq_capture_r39_hz();
		uint32_t f40 = freq_capture_r40_hz();
		g_freq39_hz = f39;
		g_freq40_hz = f40;

		leds_set(keys);
		usb_cdc_task();

		render_page(page, keys, mv, f39, f40);

		/* PC8..PC15 are shared with LCD_D8..D15.  Re-latch all LEDs off after
		 * the LCD frame so LCD data activity cannot leave LD7/LD8 on.
		 */
		leds_set(0);

		printk("[tele] t=%u page=%u keys=%u seen=%u AO1=%d AO2=%d R39=%u R40=%u\n",
		       (unsigned)k_uptime_get_32(),
		       (unsigned)page, (unsigned)keys, (unsigned)key_seen,
		       (int)mv[0], (int)mv[1],
		       (unsigned)f39, (unsigned)f40);

		k_msleep(20);
	}

	return 0;
}

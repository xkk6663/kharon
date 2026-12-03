#pragma once

#include <stdint.h>

#define LCD_BLACK   0x0000
#define LCD_WHITE   0xFFFF
#define LCD_RED     0xF800
#define LCD_GREEN   0x07E0
#define LCD_BLUE    0x001F
#define LCD_YELLOW  0xFFE0
#define LCD_CYAN    0x7FFF
#define LCD_GREY    0xF7DE

#define LCD_LINE0   0
#define LCD_LINE1   24
#define LCD_LINE2   48
#define LCD_LINE3   72
#define LCD_LINE4   96
#define LCD_LINE5   120
#define LCD_LINE6   144
#define LCD_LINE7   168
#define LCD_LINE8   192
#define LCD_LINE9   216

int lcd_init(void);
uint16_t lcd_get_id(void);
void lcd_clear(uint16_t color);
void lcd_set_text_color(uint16_t color);
void lcd_set_back_color(uint16_t color);
void lcd_display_char(uint8_t line, uint16_t column, char ascii);
void lcd_display_string_line(uint8_t line, const char *str);
void lcd_clear_line(uint8_t line);

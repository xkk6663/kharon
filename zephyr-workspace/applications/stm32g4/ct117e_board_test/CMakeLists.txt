cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ct117e_board_test)

target_sources(app PRIVATE
	src/main.c
	src/lcd_ct117e.c
	src/keys.c
	src/leds.c
	src/adc_scan.c
	src/freq_capture.c
	src/i2c_test.c
	src/spi_nor_test.c
	src/usb_cdc_test.c
)

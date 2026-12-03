#pragma once

#include <stddef.h>
#include <stdint.h>

int eeprom_board_test(uint8_t *buf, size_t len);
int mcp4017_board_test(void);
int i2c_board_test(void);

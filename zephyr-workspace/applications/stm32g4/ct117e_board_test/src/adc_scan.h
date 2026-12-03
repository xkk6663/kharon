#pragma once

#include <stdint.h>

int adc_scan_init(void);
int adc_scan_read_mv(uint8_t index, int32_t *mv);

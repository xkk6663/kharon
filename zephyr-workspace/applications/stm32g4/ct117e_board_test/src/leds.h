#pragma once

#include <stdint.h>

void leds_init(void);
void leds_set(uint8_t mask);
uint8_t leds_get(void);

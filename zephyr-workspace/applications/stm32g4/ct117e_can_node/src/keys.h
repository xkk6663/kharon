#pragma once

#include <stdint.h>
#include <zephyr/sys/util.h>

#define KEY_B1 BIT(0)
#define KEY_B2 BIT(1)
#define KEY_B3 BIT(2)
#define KEY_B4 BIT(3)

void keys_init(void);
uint8_t keys_scan(void);

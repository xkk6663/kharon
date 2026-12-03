#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>

#include "keys.h"
#include "ct117e_pins.h"

static const struct gpio_dt_spec keys[] = {
	CT117E_KEY_GPIOS
};

static uint8_t stable_state;
static uint8_t debounce_count[ARRAY_SIZE(keys)];

void keys_init(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
		if (!device_is_ready(keys[i].port)) {
			printk("[key] gpio port not ready\n");
			return;
		}
		(void)gpio_pin_configure_dt(&keys[i], GPIO_INPUT | GPIO_PULL_UP);
	}

	printk("[key] idle raw B1=%d B2=%d B3=%d B4=%d\n",
	       gpio_pin_get_raw(keys[0].port, keys[0].pin),
	       gpio_pin_get_raw(keys[1].port, keys[1].pin),
	       gpio_pin_get_raw(keys[2].port, keys[2].pin),
	       gpio_pin_get_raw(keys[3].port, keys[3].pin));
}

uint8_t keys_scan(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
		int raw = gpio_pin_get_raw(keys[i].port, keys[i].pin);
		if (raw < 0) {
			continue;
		}
		/* Buttons pull the pin to GND, external 10K + internal pull-up. */
		uint8_t pressed = (raw == 0) ? 1U : 0U;
		uint8_t mask = BIT(i);

		if (pressed == ((stable_state & mask) ? 1U : 0U)) {
			debounce_count[i] = 0;
			continue;
		}

		if (++debounce_count[i] >= 2U) {
			debounce_count[i] = 0;
			if (pressed) {
				stable_state |= mask;
				printk("[key] B%u down\n", (unsigned)(i + 1));
			} else {
				stable_state &= ~mask;
				printk("[key] B%u up\n", (unsigned)(i + 1));
			}
		}
	}

	return stable_state;
}

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>

#include "leds.h"
#include "ct117e_pins.h"

static const struct gpio_dt_spec led_data[] = {
	CT117E_LED_DATA_GPIOS
};

static const struct gpio_dt_spec led_le = CT117E_LED_LE_GPIO;
static uint8_t led_state;

void leds_init(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(led_data); i++) {
		if (!device_is_ready(led_data[i].port)) {
			printk("[led] gpio port not ready\n");
			return;
		}
		(void)gpio_pin_configure_dt(&led_data[i], GPIO_OUTPUT_LOW);
	}

	(void)gpio_pin_configure_dt(&led_le, GPIO_OUTPUT_LOW);
	led_state = 0;
	leds_set(0);
}

void leds_set(uint8_t mask)
{
	led_state = mask;

	/* 74LS573 Q0..Q7 -> 1K -> LED -> VDD.  The LED is on when Q is LOW,
	 * so the port data must be the inverse of the logical LED mask.
	 */
	uint8_t out = (uint8_t)~mask;

	/* Write all eight latch inputs in one port access.  Per-pin
	 * gpio_pin_set_dt() left PC14/PC15 in their reset-low state on this
	 * board, which made LD7/LD8 stay lit.
	 */
	gpio_port_set_masked_raw(led_data[0].port, 0xFF00U,
				 ((gpio_port_pins_t)out) << 8);

	/* 74LS573: LE high = transparent, low = latch */
	gpio_pin_set_dt(&led_le, 1);
	k_busy_wait(1);
	gpio_pin_set_dt(&led_le, 0);
}

uint8_t leds_get(void)
{
	return led_state;
}

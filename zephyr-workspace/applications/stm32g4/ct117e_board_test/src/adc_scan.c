#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>

#include "adc_scan.h"

#define ADC_CHANNEL_COUNT 4
#define ADC_VREF_MV 3300
#define ADC_RESOLUTION 12

struct adc_map {
	const struct device *dev;
	uint8_t channel;
};

/* Board exposes four usable analog inputs:
 * PA1 = AO1 (R38 pot), PA2 = AO2 (R37 pot),
 * PA3 = AO3 (MCP4017 wiper / J15), PA4 = EXT4.
 */
static const struct adc_map adc_map[ADC_CHANNEL_COUNT] = {
	{ DEVICE_DT_GET(DT_NODELABEL(adc1)), 2  }, /* PA1 ADC1_IN2  */
	{ DEVICE_DT_GET(DT_NODELABEL(adc1)), 3  }, /* PA2 ADC1_IN3  */
	{ DEVICE_DT_GET(DT_NODELABEL(adc1)), 4  }, /* PA3 ADC1_IN4  */
	{ DEVICE_DT_GET(DT_NODELABEL(adc2)), 17 }, /* PA4 ADC2_IN17 */
};

int adc_scan_init(void)
{
	for (size_t i = 0; i < ADC_CHANNEL_COUNT; i++) {
		if (!device_is_ready(adc_map[i].dev)) {
			printk("[adc] channel %u device not ready\n", (unsigned)i);
			return -ENODEV;
		}

		struct adc_channel_cfg cfg = {
			.gain = ADC_GAIN_1,
			/* STM32 ADC driver only accepts ADC_REF_INTERNAL; VREF+ is
			 * tied to VDD (3.3 V) on CT117E, so this is the board VREF.
			 */
			.reference = ADC_REF_INTERNAL,
			.acquisition_time = ADC_ACQ_TIME_MAX,
			.channel_id = adc_map[i].channel,
		};

		int err = adc_channel_setup(adc_map[i].dev, &cfg);
		if (err < 0) {
			printk("[adc] channel %u setup failed (%d)\n", (unsigned)i, err);
			return err;
		}
	}

	return 0;
}

int adc_scan_read_mv(uint8_t index, int32_t *mv)
{
	if (index >= ADC_CHANNEL_COUNT) {
		return -EINVAL;
	}

	uint16_t sample = 0;
	struct adc_sequence sequence = {
		.channels = BIT(adc_map[index].channel),
		.buffer = &sample,
		.buffer_size = sizeof(sample),
		.resolution = ADC_RESOLUTION,
	};

	int err = adc_read(adc_map[index].dev, &sequence);
	if (err < 0) {
		return err;
	}

	*mv = (int32_t)sample * ADC_VREF_MV / 4095;
	return 0;
}

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/spi.h>

#include "spi_nor_test.h"

#define NOR_NODE DT_NODELABEL(nor_flash)

#if DT_NODE_EXISTS(NOR_NODE) && DT_NODE_HAS_STATUS(DT_BUS(NOR_NODE), okay)
static const struct spi_dt_spec nor = SPI_DT_SPEC_GET(NOR_NODE,
	SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
#endif

int spi_nor_test(uint32_t *jedec_id)
{
	*jedec_id = 0U;

#if DT_NODE_EXISTS(NOR_NODE) && DT_NODE_HAS_STATUS(DT_BUS(NOR_NODE), okay)
	uint8_t tx_data[4] = {0x9F, 0x00, 0x00, 0x00};
	uint8_t rx_data[4] = {0};

	struct spi_buf tx_buf = {.buf = tx_data, .len = sizeof(tx_data)};
	struct spi_buf rx_buf = {.buf = rx_data, .len = sizeof(rx_data)};
	struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};

	if (!spi_is_ready_dt(&nor)) {
		printk("[spi] NOR flash bus not ready\n");
		return -ENODEV;
	}

	int err = spi_transceive_dt(&nor, &tx_set, &rx_set);
	if (err < 0) {
		printk("[spi] NOR JEDEC read failed (%d)\n", err);
		return err;
	}

	uint32_t id = ((uint32_t)rx_data[1] << 16) |
		      ((uint32_t)rx_data[2] << 8) |
		      (uint32_t)rx_data[3];

	*jedec_id = id;

	printk("[spi] NOR JEDEC ID = 0x%06x (%02x %02x %02x)\n",
	       id, rx_data[1], rx_data[2], rx_data[3]);

	if (id == 0U || id == 0xFFFFFFU) {
		return -EIO;
	}

	return 0;
#else
	/* SPI2 is disabled on CT117E Phase A: PB12/PB15 are ADC inputs.
	 * Do not compile any SPI device reference, so the driver cannot claim
	 * the pins or pull in the nucleo_g431rb default pinctrl.
	 */
	printk("[spi] NOR disabled (SPI2 off, PB12/PB15 used by ADC)\n");
	return -ENODEV;
#endif
}

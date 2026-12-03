#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>

#include "i2c_test.h"

#define EEPROM_NODE  DT_NODELABEL(eeprom)
#define MCP4017_NODE DT_NODELABEL(mcp4017)

static const struct i2c_dt_spec eeprom = I2C_DT_SPEC_GET(EEPROM_NODE);
static const struct i2c_dt_spec mcp4017 = I2C_DT_SPEC_GET(MCP4017_NODE);

int eeprom_board_test(uint8_t *buf, size_t len)
{
	if (buf == NULL || len == 0U) {
		return -EINVAL;
	}

	if (!i2c_is_ready_dt(&eeprom)) {
		printk("[i2c] AT24C02 bus not ready\n");
		return -ENODEV;
	}

	int err = i2c_burst_read_dt(&eeprom, 0x00, buf, len);
	if (err < 0) {
		printk("[i2c] AT24C02 read failed (%d)\n", err);
		return err;
	}

	printk("[i2c] AT24C02 @0x%02x:", eeprom.addr);
	for (size_t i = 0; i < len; i++) {
		printk(" %02x", buf[i]);
	}
	printk("\n");

	return 0;
}

int mcp4017_board_test(void)
{
	uint8_t cmd[2] = {0x00, 0x3F}; /* write wiper = 63 */

	if (!i2c_is_ready_dt(&mcp4017)) {
		printk("[i2c] MCP4017 bus not ready\n");
		return -ENODEV;
	}

	int err = i2c_write_dt(&mcp4017, cmd, sizeof(cmd));
	if (err < 0) {
		printk("[i2c] MCP4017 write failed (%d)\n", err);
		return err;
	}

	printk("[i2c] MCP4017 @0x%02x wiper=63 OK\n", mcp4017.addr);
	return 0;
}

int i2c_board_test(void)
{
	uint8_t buf[16];

	int e = eeprom_board_test(buf, sizeof(buf));
	int m = mcp4017_board_test();

	return (e == 0 && m == 0) ? 0 : -EIO;
}

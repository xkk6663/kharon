#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/usb/usb_device.h>

#include "usb_cdc_test.h"

#define CDC_NODE DT_NODELABEL(cdc_acm_uart0)

static const struct device *cdc;
static bool announced;

int usb_cdc_init(void)
{
	cdc = DEVICE_DT_GET(CDC_NODE);
	if (!device_is_ready(cdc)) {
		printk("[usb] CDC ACM device not ready\n");
		return -ENODEV;
	}

	int err = usb_enable(NULL);
	if (err < 0) {
		printk("[usb] usb_enable failed (%d)\n", err);
		return err;
	}

	printk("[usb] USB FS device enabled (PA11=DM, PA12=DP)\n");
	return 0;
}

void usb_cdc_task(void)
{
	if (cdc == NULL) {
		return;
	}

	uint32_t dtr = 0;
	int err = uart_line_ctrl_get(cdc, UART_LINE_CTRL_DTR, &dtr);

	if (err == 0 && dtr != 0U) {
		if (!announced) {
			const char banner[] = "CT117E-M4 USB CDC OK\r\n";
			for (size_t i = 0; i < sizeof(banner) - 1; i++) {
				(void)uart_poll_out(cdc, banner[i]);
			}
			announced = true;
		}

		char ch;
		while (uart_poll_in(cdc, &ch) == 0) {
			(void)uart_poll_out(cdc, ch);
		}
	} else {
		announced = false;
	}
}

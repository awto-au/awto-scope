/* MCUboot image only: PD13 low so PB12 reads the F1 key (serial-recovery entry, awto-2000#231). */
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>

static int f1_row_low(void)
{
	const struct device *gpiod = DEVICE_DT_GET(DT_NODELABEL(gpiod));

	return gpio_pin_configure(gpiod, 13, GPIO_OUTPUT_LOW);
}

/* one after the GPIO driver (CONFIG_GPIO_INIT_PRIORITY 40); SYS_INIT needs a literal */
SYS_INIT(f1_row_low, POST_KERNEL, 41);

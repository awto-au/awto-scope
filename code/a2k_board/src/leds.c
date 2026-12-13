#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <string.h>
#include "a2k_board/leds.h"

LOG_MODULE_REGISTER(a2k_leds, LOG_LEVEL_INF);

static const struct gpio_dt_spec s_run   = GPIO_DT_SPEC_GET(DT_ALIAS(led_run), gpios);
static const struct gpio_dt_spec s_hold  = GPIO_DT_SPEC_GET(DT_ALIAS(led_hold), gpios);
static const struct gpio_dt_spec s_power = GPIO_DT_SPEC_GET(DT_ALIAS(led_power), gpios);
static a2k_drv_t s_status = { .name = "leds" };

void leds_run_set(bool running)
{
	if (!s_status.ok) {
		return;
	}
	gpio_pin_set_dt(&s_run, running);
	gpio_pin_set_dt(&s_hold, !running);
}

void leds_power_set(bool on)
{
	if (s_status.ok) {
		gpio_pin_set_dt(&s_power, on);
	}
}

int leds_init(void)
{
	const struct gpio_dt_spec *all[] = { &s_run, &s_hold, &s_power };

	s_status.enabled = true;
	for (size_t i = 0; i < ARRAY_SIZE(all); i++) {
		int rc = gpio_is_ready_dt(all[i]) ? gpio_pin_configure_dt(all[i], GPIO_OUTPUT_INACTIVE)
						  : -ENODEV;
		if (rc) {
			s_status.err = rc;
			LOG_ERR("leds: pin %u not configured (%d)", all[i]->pin, rc);
			return rc;
		}
	}
	s_status.ok = true;
	leds_power_set(true);
	leds_run_set(false);
	LOG_INF("leds: power PB8 on, run/hold PE5/PE3");
	return 0;
}

const a2k_drv_t *leds_status(void) { return &s_status; }

/* led run|stop|power-on|power-off */
static int cmd_led(const struct shell *sh, size_t argc, char **argv)
{
	if (argc != 2) {
		shell_print(sh, "usage: led run|stop|power-on|power-off");
		return -EINVAL;
	}
	if (!strcmp(argv[1], "run")) {
		leds_run_set(true);
	} else if (!strcmp(argv[1], "stop")) {
		leds_run_set(false);
	} else if (!strcmp(argv[1], "power-on")) {
		leds_power_set(true);
	} else if (!strcmp(argv[1], "power-off")) {
		leds_power_set(false);
	} else {
		shell_print(sh, "usage: led run|stop|power-on|power-off");
		return -EINVAL;
	}
	return 0;
}
SHELL_CMD_REGISTER(led, NULL, "Front-panel LEDs: led run|stop|power-on|power-off", cmd_led);

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include "a2k_board/keypad.h"
#include "a2k_board/supervisor.h"

LOG_MODULE_REGISTER(a2k_keypad, LOG_LEVEL_INF);

/* 5x4 matrix scanned from a k_timer, as stock fw_tim4_irq_handler does from TIM4.
 * No debounce until bounce is seen on the bench (stock votes 3-of-3).
 * DT kscan0 holds the pins: col-gpios = scan outputs (panel rows), row-gpios = read
 * inputs (panel columns). key = scan*4 + (3 - read) + 1: PB12 is the leftmost column (#228). */
#define KP_NODE   DT_NODELABEL(kscan0)
#define PHYS_ROWS DT_PROP_LEN(KP_NODE, col_gpios)   /* keys down: scan outputs */
#define PHYS_COLS DT_PROP_LEN(KP_NODE, row_gpios)   /* keys across: read inputs */

#define KP_SPEC(node, prop, idx) GPIO_DT_SPEC_GET_BY_IDX(node, prop, idx),
static const struct gpio_dt_spec s_scan[] = { DT_FOREACH_PROP_ELEM(KP_NODE, col_gpios, KP_SPEC) };
static const struct gpio_dt_spec s_read[] = { DT_FOREACH_PROP_ELEM(KP_NODE, row_gpios, KP_SPEC) };

BUILD_ASSERT(PHYS_ROWS * PHYS_COLS <= 32, "matrix state is one uint32_t");

/* 10 ms: far under the ~100 ms where a press feels late; stock scans every 40 ms */
#define KP_SCAN_MS 10

static uint32_t s_down;   /* bit (scan*PHYS_COLS + read) set = pressed */

static void keypad_scan(struct k_timer *t)
{
	ARG_UNUSED(t);
	uint32_t now = 0;

	for (int s = 0; s < PHYS_ROWS; s++) {
		gpio_pin_set_dt(&s_scan[s], 1);   /* active-low: drives the line low */
		k_busy_wait(1);   /* settle: stock reads after a few SPL calls (< 1 us); 1 us = API floor */
		for (int r = 0; r < PHYS_COLS; r++) {
			if (gpio_pin_get_dt(&s_read[r]) > 0) {
				now |= BIT(s * PHYS_COLS + r);
			}
		}
		gpio_pin_set_dt(&s_scan[s], 0);
	}

	uint32_t pressed = now & ~s_down;

	s_down = now;
	while (pressed) {
		int bit = __builtin_ctz(pressed);
		int s = bit / PHYS_COLS, r = bit % PHYS_COLS;
		uint8_t key = s * PHYS_COLS + (PHYS_COLS - 1 - r) + 1;

		pressed &= pressed - 1;
		LOG_INF("key %2u  scan=%d read=%d", key, s, r);
		supervisor_post(MSG_KEYPAD, key);
	}
}

static K_TIMER_DEFINE(s_kp_timer, keypad_scan, NULL);

void keypad_init(void)
{
	for (int i = 0; i < PHYS_ROWS; i++) {
		if (gpio_pin_configure_dt(&s_scan[i], GPIO_OUTPUT_INACTIVE)) {
			LOG_ERR("keypad: scan pin %d config failed", i);
			return;
		}
	}
	for (int i = 0; i < PHYS_COLS; i++) {
		if (gpio_pin_configure_dt(&s_read[i], GPIO_INPUT)) {
			LOG_ERR("keypad: read pin %d config failed", i);
			return;
		}
	}
	k_timer_start(&s_kp_timer, K_MSEC(KP_SCAN_MS), K_MSEC(KP_SCAN_MS));
	LOG_INF("keypad: %d across x %d down, scan every %d ms, no debounce",
		PHYS_COLS, PHYS_ROWS, KP_SCAN_MS);
}

/* `key <1-20>`: inject a key press, as if pressed on the panel */
static int cmd_key(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	long key = strtol(argv[1], NULL, 0);

	if (key < 1 || key > PHYS_ROWS * PHYS_COLS) {
		shell_error(sh, "key 1-%d", PHYS_ROWS * PHYS_COLS);
		return -EINVAL;
	}
	return supervisor_post(MSG_KEYPAD, (uint32_t)key);
}
SHELL_CMD_ARG_REGISTER(key, NULL, "key <1-20>: inject a key press", cmd_key, 2, 0);

/* Diag: poll the ISR stack's 0xAA fill; panic when the headroom is nearly gone (awto-2000#264). */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include "a2k_board/isr_stack_watch.h"

LOG_MODULE_REGISTER(isr_watch, LOG_LEVEL_INF);

/* Poll: matches the keypad ISR period, the most frequent ISR source. */
#define POLL_MS 10
/* Headroom floor: one 32 B exception frame plus one nested leaf call. */
#define FLOOR_B 64
/* Runs on sysworkq: its stack carries the LOG_ERR + k_panic of the trip path (CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE, hw.conf). */

K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS, CONFIG_ISR_STACK_SIZE);

size_t isr_stack_unused(size_t *size)
{
	const volatile uint8_t *buf = K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]);
	size_t unused = 0;

	*size = K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]);
	while (unused < *size && buf[unused] == 0xaa) {
		unused++;
	}
	return unused;
}

static void watch_fn(struct k_work *w)
{
	size_t size;
	const size_t unused = isr_stack_unused(&size);

	if (unused < FLOOR_B) {
		LOG_ERR("ISR stack headroom %u of %u B", (unsigned int)unused, (unsigned int)size);
		k_panic();
	}
	k_work_reschedule(k_work_delayable_from_work(w), K_MSEC(POLL_MS));
}

static K_WORK_DELAYABLE_DEFINE(s_watch, watch_fn);

static int watch_start(void)
{
	k_work_schedule(&s_watch, K_MSEC(POLL_MS));
	return 0;
}
SYS_INIT(watch_start, APPLICATION, 99);

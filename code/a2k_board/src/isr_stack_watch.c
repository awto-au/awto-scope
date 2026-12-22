/* Diag: poll the ISR stack's 0xAA fill; panic when the headroom is nearly gone (awto-2000#264). */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(isr_watch, LOG_LEVEL_INF);

/* Poll: matches the keypad ISR period, the most frequent ISR source. */
#define POLL_MS 10
/* Headroom floor: one 32 B exception frame plus one nested leaf call. */
#define FLOOR_B 64
/* Own thread: sysworkq blocks ~1 s in the DMM bring-up. Stack covers an immediate-mode LOG_ERR. */
#define WATCH_STACK 768

K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS, CONFIG_ISR_STACK_SIZE);

static void watch_thread(void *a, void *b, void *c)
{
	const volatile uint8_t *buf = K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]);
	size_t size = K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]);

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	for (;;) {
		size_t unused = 0;

		while (unused < size && buf[unused] == 0xaa) {
			unused++;
		}
		if (unused < FLOOR_B) {
			LOG_ERR("ISR stack headroom %u of %u B", (unsigned int)unused,
				(unsigned int)size);
			k_panic();
		}
		k_msleep(POLL_MS);
	}
}
K_THREAD_DEFINE(isr_watch, WATCH_STACK, watch_thread, NULL, NULL, NULL,
		K_HIGHEST_APPLICATION_THREAD_PRIO, 0, 0);

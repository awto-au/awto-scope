/* Log backend on the console TX ring: one path for USART1 DMA and the USB CDC mirror (awto-2000#250). */
#include <zephyr/kernel.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_output.h>
#include "a2k_board/shell_uart_ring.h"

static int out(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);
	aw2_console_log_write(data, length);
	return length;
}

static uint8_t buf[CONFIG_AW2_LOG_CONSOLE_BUF];
LOG_OUTPUT_DEFINE(log_out, out, buf, sizeof(buf));

static void process(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);
	/* Formatting needs more than the 512 B ISR stack, which borders a heap (awto-2000#264) */
	if (k_is_in_isr() && aw2_console_log_isr_drop()) {
		return;
	}
	/* IRQs off: the shared line buffer must not be re-entered from an ISR or a preempting thread */
	unsigned int key = irq_lock();

	log_output_msg_process(&log_out, &msg->log, log_backend_std_get_flags());
	irq_unlock(key);
}

static void panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
	aw2_console_log_panic();
	log_backend_std_panic(&log_out);
}

static const struct log_backend_api api = {
	.process = process,
	.panic = panic,
};

LOG_BACKEND_DEFINE(log_backend_console, api, true);

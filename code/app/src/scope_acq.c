#include "scope_acq.h"

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(scope_acq, LOG_LEVEL_INF);

/* Background producer: never starves the UI (main, priority 0) or the shell. */
#define ACQ_PRIORITY   K_LOWEST_APPLICATION_THREAD_PRIO
#define ACQ_STACK_SIZE 1024

/* Frozen ring, oldest first: oldest = wp + post + 2, trigger at DEPTH - post - 2
 * (rtl/scope_capture.py: trigger cycle writes 1 sample, POST writes post + 1). */
static const struct fpga_trigger s_trig = {
	.edge = FPGA_EDGE_RISING, .level = 128, .hyst = 8,
	.post = FPGA_CAPTURE_DEPTH - 2 - SCOPE_ACQ_TRIG_INDEX,
};

/* One capture per displayed frame: start() requests the first, each consumed frame
 * requests the next. Frames the screen never draws would be wasted SPI traffic. */
static atomic_t s_running;
static K_SEM_DEFINE(s_go, 0, 1);
static K_MUTEX_DEFINE(s_lock);
static struct scope_frame s_latest;
static uint8_t s_back[FPGA_CAPTURE_DEPTH];

void scope_acq_start(void)
{
	atomic_set(&s_running, 1);
	k_sem_give(&s_go);
}

void scope_acq_stop(void)
{
	atomic_set(&s_running, 0);
}

bool scope_acq_latest(struct scope_frame *out, uint32_t *seen)
{
	bool fresh = false;

	k_mutex_lock(&s_lock, K_FOREVER);
	if (s_latest.seq != *seen) {
		*out = s_latest;
		*seen = s_latest.seq;
		fresh = true;
	}
	k_mutex_unlock(&s_lock);
	if (fresh) {
		k_sem_give(&s_go);
	}
	return fresh;
}

static void acq_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (true) {
		k_sem_take(&s_go, K_FOREVER);
		if (!atomic_get(&s_running) || !fpga_status()->ok) {
			continue;
		}
		uint8_t wp;
		int rc = fpga_capture(&s_trig, &wp);

		if (rc == 0) {
			uint16_t oldest = (wp + s_trig.post + 2) & (FPGA_CAPTURE_DEPTH - 1);

			rc = fpga_read(FPGA_CAPTURE_BASE + oldest, s_back, sizeof(s_back));
		}
		if (rc) {
			if (rc != -ETIMEDOUT) {   /* no trigger yet is normal */
				LOG_WRN("scope_acq: capture failed rc=%d", rc);
			}
			k_sem_give(&s_go);        /* nothing to display: re-arm */
			continue;
		}
		k_mutex_lock(&s_lock, K_FOREVER);
		memcpy(s_latest.s, s_back, sizeof(s_back));
		s_latest.level = s_trig.level;
		s_latest.seq++;
		k_mutex_unlock(&s_lock);
	}
}

K_THREAD_DEFINE(scope_acq, ACQ_STACK_SIZE, acq_thread, NULL, NULL, NULL, ACQ_PRIORITY, 0, 0);

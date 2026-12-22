#include <zephyr/kernel.h>
#include "bench_cnt.h"

#if defined(CONFIG_AW2_BENCH_LOAD)
/* Below every other thread (idle level; shell, usb, acq are at <= 14), started only for a run. */
static K_THREAD_STACK_DEFINE(s_cnt_stack, 384);
static struct k_thread s_cnt_thr;
static volatile uint32_t s_cnt;
static volatile bool s_cnt_stop;

static void cnt_entry(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	while (!s_cnt_stop) {
		s_cnt++;
	}
}

void bench_cnt_start(void)
{
	s_cnt_stop = false;
	k_thread_create(&s_cnt_thr, s_cnt_stack, K_THREAD_STACK_SIZEOF(s_cnt_stack), cnt_entry,
			NULL, NULL, NULL, K_IDLE_PRIO, 0, K_NO_WAIT);
}

/* The thread exits on its next pass once scheduled; join with a short limit, expiry: abort */
void bench_cnt_stop(void)
{
	s_cnt_stop = true;
	if (k_thread_join(&s_cnt_thr, K_MSEC(10)) != 0) {
		k_thread_abort(&s_cnt_thr);
	}
}

uint32_t bench_cnt_read(void)
{
	return s_cnt;
}
#endif

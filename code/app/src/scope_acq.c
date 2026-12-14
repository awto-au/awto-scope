#include "scope_acq.h"

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"
#if defined(CONFIG_AW2_UFM)
#include "a2k_board/persist.h"
#endif
#if defined(CONFIG_AW2_LEDS)
#include "a2k_board/leds.h"
#endif

LOG_MODULE_REGISTER(scope_acq, LOG_LEVEL_INF);

/* Background producer: never starves the UI (main, priority 0) or the shell. */
#define ACQ_PRIORITY   K_LOWEST_APPLICATION_THREAD_PRIO
#define ACQ_STACK_SIZE 512    /* 1.25 x measured peak, awto-2000#235 */

/* Frozen ring, oldest first: oldest = wp + post + 2, trigger at DEPTH - post - 2
 * (rtl/scope_capture.py: trigger cycle writes 1 sample, POST writes post + 1). */
static struct fpga_trigger s_trig = {
	.edge = FPGA_EDGE_RISING, .level = 128, .hyst = SCOPE_ACQ_HYST,
	.post = FPGA_CAPTURE_DEPTH - 2 - SCOPE_ACQ_TRIG_INDEX,
};
static uint8_t s_tb = SCOPE_ACQ_TB_DEFAULT;
static atomic_t s_started;       /* captures begun */

/* Armed: check STATUS once per display refresh; a result can't be shown sooner. */
#define WAIT_POLL_MS CONFIG_LV_DEF_REFR_PERIOD

/* One capture per displayed frame: start() requests the first, each consumed frame
 * requests the next. Frames the screen never draws would be wasted SPI traffic. */
static atomic_t s_running;
static atomic_t s_trig_gen;      /* bumped by set_trigger: re-arm with the new settings */
static K_SEM_DEFINE(s_go, 0, 1);
static K_MUTEX_DEFINE(s_lock);   /* guards s_trig and s_latest */
static struct scope_frame s_latest;
static uint8_t s_back[FPGA_CAPTURE_DEPTH];

void scope_acq_start(void)
{
	atomic_set(&s_running, 1);
#if defined(CONFIG_AW2_LEDS)
	leds_run_set(true);
#endif
	k_sem_give(&s_go);
}

void scope_acq_stop(void)
{
	atomic_set(&s_running, 0);
#if defined(CONFIG_AW2_LEDS)
	leds_run_set(false);
#endif
}

bool scope_acq_running(void)
{
	return atomic_get(&s_running) != 0;
}

void scope_acq_set_trigger(uint8_t level, uint8_t edge)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_trig.level = CLAMP(level, SCOPE_ACQ_LEVEL_MIN, SCOPE_ACQ_LEVEL_MAX);
	s_trig.edge = edge;
	k_mutex_unlock(&s_lock);
	atomic_inc(&s_trig_gen);
}

void scope_acq_get_trigger(uint8_t *level, uint8_t *edge)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	*level = s_trig.level;
	*edge = s_trig.edge;
	k_mutex_unlock(&s_lock);
}

void scope_acq_set_timebase(uint8_t tb)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_tb = MIN(tb, a2k_tb_count - 1);
	k_mutex_unlock(&s_lock);
	atomic_inc(&s_trig_gen);
}

uint8_t scope_acq_get_timebase(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	uint8_t tb = s_tb;

	k_mutex_unlock(&s_lock);
	return tb;
}

/* Capture is CH1 on both interleaved slices = stock single-channel mode 0, channel 0. */
static uint16_t cal_gain(uint16_t mv_per_div)
{
#if defined(CONFIG_AW2_UFM)
	return a2k_cal_gain(persist_stock_cal(), 0, 0, a2k_cal_step(mv_per_div));
#else
	ARG_UNUSED(mv_per_div);
	return A2K_CAL_UNITY;
#endif
}

uint16_t scope_acq_gain(void)
{
	struct fpga_afe a;

	return cal_gain(fpga_afe_get(0, &a) ? FPGA_AFE_DEFAULT.mv_per_div : a.mv_per_div);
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

/* Wait for a capture begun after the call: the in-flight one finishes, then a new one.
 * Each takes <= 2 records of samples (fill + one signal period within a record) plus one
 * status poll; x1.25 per the timeout rule. */
bool scope_acq_fresh(struct scope_frame *out)
{
	uint32_t seen = 0;
	uint32_t after = (uint32_t)atomic_get(&s_started);
	int64_t t0 = k_uptime_get();
	float rec_ms = FPGA_CAPTURE_DEPTH * a2k_sample_s(a2k_tb_decim(
		a2k_tb_ns[scope_acq_get_timebase()], FPGA_CAPTURE_DEPTH)) * 1000.0f;
	int64_t limit_ms = (int64_t)(1.25f * 2.0f * (2.0f * rec_ms + WAIT_POLL_MS)) + 1;
	bool any = scope_acq_latest(out, &seen);

	while (scope_acq_running() && !(any && out->start > after)) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: no fresh capture in %lld ms (limit %lld ms)",
				k_uptime_get() - t0, limit_ms);
			break;
		}
		k_sleep(K_MSEC(1));
		any |= scope_acq_latest(out, &seen);
	}
	return any;
}

static int arm(const struct fpga_trigger *t)
{
	const uint8_t tcfg[] = { t->edge, t->level, t->hyst };
	const uint8_t go = 1;
	int rc = fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));

	rc = rc ?: fpga_write(FPGA_REG_DECIM, &t->decim, 1);
	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, &t->post, 1);
	return rc ?: fpga_write(FPGA_REG_CTRL, &go, 1);
}

/* Arm, then wait for the freeze. Returns 0 with *wp set, -EAGAIN if stopped or the
 * trigger settings changed (caller re-arms), or an SPI error. */
static int capture(const struct fpga_trigger *t, atomic_val_t gen, uint8_t *wp)
{
	uint8_t st = 0;
	int rc = arm(t);

	while (rc == 0) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			return fpga_read(FPGA_REG_WPTRIG, wp, 1);
		}
		if (!atomic_get(&s_running) || atomic_get(&s_trig_gen) != gen) {
			return -EAGAIN;
		}
		k_sleep(K_MSEC(WAIT_POLL_MS));
	}
	return rc;
}

static void acq_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (true) {
		k_sem_take(&s_go, K_FOREVER);
		if (!atomic_get(&s_running) || !fpga_status()->ok) {
			continue;
		}
		struct fpga_trigger trig;
		struct fpga_afe afe;
		atomic_val_t gen = atomic_get(&s_trig_gen);
		uint8_t wp, tb;

		/* volts need a known V/div: latching relays are unknown until first set */
		if (fpga_afe_get(0, &afe)) {
			afe = FPGA_AFE_DEFAULT;
			if (fpga_afe_apply(0, &afe)) {
				LOG_WRN("scope_acq: default front end not applied");
			}
		}
		k_mutex_lock(&s_lock, K_FOREVER);
		trig = s_trig;
		tb = s_tb;
		k_mutex_unlock(&s_lock);
		trig.decim = (uint8_t)a2k_tb_decim(a2k_tb_ns[tb], FPGA_CAPTURE_DEPTH);
		uint32_t start = (uint32_t)atomic_inc(&s_started) + 1u;

		int rc = capture(&trig, gen, &wp);

		if (rc == 0) {
			uint16_t oldest = (wp + trig.post + 2) & (FPGA_CAPTURE_DEPTH - 1);

			rc = fpga_read(FPGA_CAPTURE_BASE + oldest, s_back, sizeof(s_back));
		}
		if (rc) {
			if (rc != -EAGAIN) {
				LOG_WRN("scope_acq: capture failed rc=%d", rc);
				k_sleep(K_MSEC(WAIT_POLL_MS));   /* don't spin on a persistent fault */
			}
			k_sem_give(&s_go);        /* re-arm: new settings, or retry after an error */
			continue;
		}
		uint16_t gain = cal_gain(afe.mv_per_div);

		a2k_cal_apply(gain, s_back, sizeof(s_back));
		k_mutex_lock(&s_lock, K_FOREVER);
		memcpy(s_latest.s, s_back, sizeof(s_back));
		s_latest.gain = gain;
		s_latest.level = trig.level;
		s_latest.edge = trig.edge;
		s_latest.tb = tb;
		s_latest.decim = trig.decim;
		s_latest.mv_per_div = afe.mv_per_div;
		s_latest.start = start;
		s_latest.seq++;
		k_mutex_unlock(&s_lock);
	}
}

K_THREAD_DEFINE(scope_acq, ACQ_STACK_SIZE, acq_thread, NULL, NULL, NULL, ACQ_PRIORITY, 0, 0);

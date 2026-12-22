#include "cal_run.h"
#include "scope_acq.h"
#include "scope_acq_priv.h"
#include "scope_cfg.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"
#include "a2k/dsp/meas_all.h"
#include "a2k_board/awg.h"
#if defined(CONFIG_AW2_LEDS)
#include "a2k_board/leds.h"
#endif

LOG_MODULE_REGISTER(scope_acq, LOG_LEVEL_INF);

/* Above the UI (main 6): a render pass must not delay a capture; consumer-paced via acq_go, so it can't hog (awto-2000#289). */
#define ACQ_PRIORITY   5
#define ACQ_STACK_SIZE 1456   /* 1.25 x tour peak, bench/results/stack_tour/20261223-063309.json (awto-2000#404) */

/* Frozen ring, oldest first: oldest = wp + post + 2, trigger at DEPTH - post - 2
 * (rtl/scope_capture.py: trigger cycle writes 1 sample, POST writes post + 1). */
static struct fpga_trigger s_trig = {
	.edge = FPGA_EDGE_RISING, .level = 128, .hyst = SCOPE_ACQ_HYST,
	.post = FPGA_CAPTURE_DEPTH - 2 - SCOPE_ACQ_TRIG_INDEX,
};
static uint8_t s_tb = SCOPE_ACQ_TB_DEFAULT;

#define WRN_PERIOD_MS 5000   /* over-limit capture warning: once per period, the rest counted (UART backlog slows the next frame) */

/* One capture per displayed frame: start() requests the first, each consumed frame
 * requests the next. Frames the screen never draws would be wasted SPI traffic. */
atomic_t acq_running;
atomic_t acq_trig_gen;
atomic_t acq_started;
atomic_t acq_mean;
atomic_t acq_state;
atomic_t acq_idle_state;
static atomic_t s_force;         /* forced trigger pending */
K_SEM_DEFINE(acq_go, 0, 1);
static K_MUTEX_DEFINE(s_lock);   /* guards s_trig and acq_latest */
K_MUTEX_DEFINE(acq_hw);
struct scope_frame acq_latest;
const struct acq_backend *acq_be;
static struct scope_frame s_work;   /* capture target; copied to acq_latest when complete */

void scope_acq_start(void)
{
	atomic_set(&acq_running, 1);
#if defined(CONFIG_AW2_LEDS)
	leds_run_set(true);
#endif
	k_sem_give(&acq_go);
}

void scope_acq_stop(void)
{
	atomic_set(&acq_running, 0);
#if defined(CONFIG_AW2_LEDS)
	leds_run_set(false);
#endif
}

bool scope_acq_running(void)
{
	return atomic_get(&acq_running) != 0;
}

void scope_acq_kick(void)
{
	atomic_inc(&acq_trig_gen);
}

uint32_t scope_acq_started(void)
{
	return (uint32_t)atomic_get(&acq_started);
}

void scope_acq_force(void)
{
	atomic_set(&s_force, 1);
	atomic_inc(&acq_trig_gen);
}

enum scope_status scope_acq_status(void)
{
	return atomic_get(&acq_running) ? (enum scope_status)atomic_get(&acq_state) : SCOPE_ST_STOP;
}

const char *scope_status_name(enum scope_status st)
{
	static const char * const n[] = { "STOP", "AUTO", "WAIT", "TRIG'D", "ROLL" };

	return n[st];
}

/* Middle of the frame's source channel, as a raw trigger code. */
static uint8_t mid_level(const struct scope_frame *f)
{
	const uint8_t *d = f->src ? f->s2 : f->s;
	unsigned int mn = 255, mx = 0;

	for (size_t i = 0; i < sizeof(f->s); i++) {
		mn = MIN(mn, d[i]);
		mx = MAX(mx, d[i]);
	}
	uint16_t gain = f->src ? f->gain2 : f->gain;

	return (uint8_t)CLAMP(a2k_cal_inv(gain ? gain : A2K_CAL_UNITY, (int)(mn + mx) / 2),
			      SCOPE_ACQ_LEVEL_MIN, SCOPE_ACQ_LEVEL_MAX);
}

void scope_frame_meas(const struct scope_frame *f, unsigned int ch, unsigned int i0, unsigned int n, struct a2k_meas_all *out)
{
	const uint8_t *s = ch ? f->s2 : f->s;

	if (f->pairs) {
		i0 &= ~1u;
		n &= ~1u;
		a2k_meas_all_env(s + i0, (uint16_t)n, out);
	} else {
		a2k_meas_all(s + i0, (uint16_t)n, out);
	}
	const float p = (float)f->vpos[ch];

	if (p != 0.0f) {   /* levels are about 128 + position: refer them to 0 V (rms is about 128, mean is a level) */
		static const uint8_t lvl[] = { A2K_M_MEAN, A2K_M_MAX, A2K_M_MIN, A2K_M_VTOP, A2K_M_VMID, A2K_M_VBASE };
		const float d = out->v[A2K_M_MEAN] - (float)A2K_ZERO_CODE;

		out->v[A2K_M_RMS] = sqrtf(MAX(out->v[A2K_M_RMS] * out->v[A2K_M_RMS] - 2.0f * p * d + p * p, 0.0f));
		for (unsigned int k = 0; k < sizeof(lvl); k++) {
			out->v[lvl[k]] -= p;
		}
	}
}

bool scope_acq_trigger_50_of(const struct scope_frame *f)
{
	uint8_t old, edge;

	if (!f->seq) {
		return false;
	}
	scope_acq_get_trigger(&old, &edge);
	scope_acq_set_trigger(mid_level(f), edge);
	return true;
}

bool scope_acq_trigger_50(void)
{
	uint8_t level = 0, edge, old;
	bool ok = false;

	k_mutex_lock(&s_lock, K_FOREVER);
	if (acq_latest.seq) {
		level = mid_level(&acq_latest);
		ok = true;
	}
	k_mutex_unlock(&s_lock);
	if (ok) {
		scope_acq_get_trigger(&old, &edge);
		scope_acq_set_trigger(level, edge);
	}
	return ok;
}

void scope_acq_set_trigger(uint8_t level, uint8_t edge)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_trig.level = CLAMP(level, SCOPE_ACQ_LEVEL_MIN, SCOPE_ACQ_LEVEL_MAX);
	s_trig.edge = edge;
	k_mutex_unlock(&s_lock);
	atomic_inc(&acq_trig_gen);
	scope_persist_touch();
}

void scope_acq_get_trigger(uint8_t *level, uint8_t *edge)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	*level = s_trig.level;
	*edge = s_trig.edge;
	k_mutex_unlock(&s_lock);
}

void scope_acq_set_mean_mode(bool on)
{
	if (atomic_set(&acq_mean, on) != on) {
		atomic_inc(&acq_trig_gen);   /* re-arm: the frames in flight were captured in the other mode */
	}
}

void scope_acq_set_timebase(uint8_t tb)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_tb = MIN(tb, A2K_TB_AW2_COUNT - 1);   /* what the capture runs: a larger s_tb never settles (awto-2000#337) */
	k_mutex_unlock(&s_lock);
	atomic_inc(&acq_trig_gen);
	scope_persist_touch();
}

uint8_t scope_acq_get_timebase(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	uint8_t tb = s_tb;

	k_mutex_unlock(&s_lock);
	return tb;
}

bool scope_acq_latest(struct scope_frame *out, uint32_t *seen)
{
	bool fresh = false;

	k_mutex_lock(&s_lock, K_FOREVER);
	if (acq_latest.seq != *seen) {
		*out = acq_latest;
		*seen = acq_latest.seq;
		fresh = true;
	}
	k_mutex_unlock(&s_lock);
	if (fresh) {
		k_sem_give(&acq_go);
	}
	return fresh;
}

void scope_acq_inject(const struct scope_frame *f)
{
	scope_acq_stop();
	k_mutex_lock(&s_lock, K_FOREVER);
	uint32_t seq = acq_latest.seq + 1;

	acq_latest = *f;
	acq_latest.seq = seq;
	k_mutex_unlock(&s_lock);
}

/* aw2_gateware answering is the only backend. */
static const struct acq_backend *pick(void)
{
	return fpga_status()->ok ? &acq_aw2 : NULL;
}

static void invert(uint8_t *s, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		s[i] = (uint8_t)MIN(256 - s[i], 255);
	}
}

/* Per-capture frame header from the settings; returns the state shown while no edge has come. */
static int work_begin(const struct scope_cfg *cfg, const struct fpga_trigger *trig)
{
	const struct acq_mode md = acq_mode_of(cfg);

	s_work.level = trig->level;
	s_work.edge = trig->edge;
	s_work.sweep = atomic_get(&acq_mean) ? SCOPE_SWEEP_AUTO : cfg->sweep;   /* the meter reads whatever is there */
	/* one channel on: the trigger follows it (stock); both off: no trigger source */
	s_work.src = md.dual ? cfg->trig_src : md.ch;
	s_work.src_off = !md.dual && !cfg->ch[md.ch].on;
	s_work.have = 0;
	s_work.vpos[0] = (int16_t)scope_acq_vpos_dac(0);
	s_work.vpos[1] = (int16_t)scope_acq_vpos_dac(1);
	s_work.force = atomic_get(&s_force) != 0;
	s_work.triggered = false;
	s_work.roll = s_work.tb >= A2K_TB_AW2_ROLL && !aw2_dig();
	s_work.trig_idx = SCOPE_ACQ_TRIG_INDEX;
	s_work.decim = 0;   /* aw2_capture sets the ring decimation */
	s_work.start = (uint32_t)atomic_inc(&acq_started) + 1u;
	acq_pos_mark(s_work.start);
	return s_work.roll ? SCOPE_ST_ROLL : s_work.sweep == SCOPE_SWEEP_AUTO ? SCOPE_ST_AUTO : SCOPE_ST_WAIT;
}

/* Rate-limited warning for an AUTO / forced / roll capture that ran past its worst case. */
static void slow_warn(int64_t began_ms, uint32_t worst, int rc)
{
	static int64_t s_wrn_at;
	static uint32_t s_wrn_skipped;

	if (k_uptime_get() - began_ms <= worst || !(s_work.sweep == SCOPE_SWEEP_AUTO || s_work.force || s_work.roll)) {
		return;
	}
	if (k_uptime_get() - s_wrn_at >= WRN_PERIOD_MS || !s_wrn_at) {
		LOG_WRN("scope_acq: capture %lld ms (worst %u ms) rc=%d, %u more since the last warning",
			k_uptime_get() - began_ms, worst, rc, s_wrn_skipped);
		s_wrn_at = k_uptime_get();
		s_wrn_skipped = 0;
	} else {
		s_wrn_skipped++;
	}
}

/* The finished capture becomes the newest frame; invert acts on the copy only (roll keeps raw history). */
static void frame_publish(const struct scope_cfg *cfg)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_work.seq = acq_latest.seq + 1;
	acq_latest = s_work;
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		if (cfg->ch[ch].invert) {
			invert(ch ? acq_latest.s2 : acq_latest.s, FPGA_CAPTURE_DEPTH);
		}
	}
	k_mutex_unlock(&s_lock);
}

static void acq_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	acq_ring_init();

	while (true) {
		k_sem_take(&acq_go, K_FOREVER);
		const struct acq_backend *be = atomic_get(&acq_running) ? pick() : NULL;

		if (!be) {
			continue;
		}
		k_mutex_lock(&acq_hw, K_FOREVER);
		if (!atomic_get(&acq_running)) {   /* stopped while waiting for the cal path */
			k_mutex_unlock(&acq_hw);
			continue;
		}
		acq_be = be;
		struct fpga_trigger trig;
		struct scope_cfg cfg;
		atomic_val_t gen = atomic_get(&acq_trig_gen);

		acq_afe_sync();
		scope_cfg_get(&cfg);
		k_mutex_lock(&s_lock, K_FOREVER);
		trig = s_trig;
		s_work.tb = MIN(s_tb, A2K_TB_AW2_COUNT - 1);
		k_mutex_unlock(&s_lock);
		const int idle = work_begin(&cfg, &trig);

		atomic_set(&acq_idle_state, idle);
		if (s_work.roll || atomic_get(&acq_state) != SCOPE_ST_TRIGD) {   /* TRIG'D holds until a capture waits for its edge */
			atomic_set(&acq_state, idle);
		}
		const uint32_t awg_g = awg_gen();
		const int64_t c1 = k_uptime_get();

		acq_settle_armed(gen, awg_g, s_work.tb);
		const int rc = be->capture(&s_work, gen);

		k_mutex_unlock(&acq_hw);
		slow_warn(c1, be->worst_ms(s_work.tb), rc);
		if (rc) {
			if (rc != -EAGAIN) {
				LOG_WRN("scope_acq: capture failed rc=%d", rc);
				k_sleep(K_MSEC(WAIT_POLL_MS));   /* don't spin on a persistent fault */
			}
			k_sem_give(&acq_go);        /* re-arm: new settings, or retry after an error */
			continue;
		}
		if (s_work.force) {
			atomic_set(&s_force, 0);
		}
		frame_publish(&cfg);
		acq_settle_done(gen, awg_g, s_work.tb);   /* only once the frame is readable: a poller must not see the previous one */
		if (!s_work.roll) {
			atomic_set(&acq_state, s_work.triggered ? SCOPE_ST_TRIGD : idle);
		} else {
			k_sem_give(&acq_go);   /* roll: the next point is due whether or not a frame was consumed */
		}
		if (s_work.sweep == SCOPE_SWEEP_SINGLE && !s_work.roll) {
			scope_acq_stop();
		}
	}
}

K_THREAD_DEFINE(scope_acq, ACQ_STACK_SIZE, acq_thread, NULL, NULL, NULL, ACQ_PRIORITY, 0, 0);


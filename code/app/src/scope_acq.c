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
#include "a2k/dsp/acq_limit.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#if defined(CONFIG_AW2_UFM)
#include "a2k_board/persist.h"
#endif
#if defined(CONFIG_AW2_LEDS)
#include "a2k_board/leds.h"
#endif
#if defined(CONFIG_AW2_STOCK_FPGA)
#include "a2k_board/stock_fpga.h"
#endif

LOG_MODULE_REGISTER(scope_acq, LOG_LEVEL_INF);

/* Above the UI (main 6): a render pass must not delay a capture; consumer-paced via s_go, so it can't hog (awto-2000#289). */
#define ACQ_PRIORITY   5
#define ACQ_STACK_SIZE 1080   /* 1.25 x measured peak (kernel thread stacks), awto-2000#292 */

/* Frozen ring, oldest first: oldest = wp + post + 2, trigger at DEPTH - post - 2
 * (rtl/scope_capture.py: trigger cycle writes 1 sample, POST writes post + 1). */
static struct fpga_trigger s_trig = {
	.edge = FPGA_EDGE_RISING, .level = 128, .hyst = SCOPE_ACQ_HYST,
	.post = FPGA_CAPTURE_DEPTH - 2 - SCOPE_ACQ_TRIG_INDEX,
};
static uint8_t s_tb = SCOPE_ACQ_TB_DEFAULT;
static atomic_t s_started;       /* captures begun */

#define WAIT_POLL_MS SCOPE_ACQ_POLL_MS

/* One capture per displayed frame: start() requests the first, each consumed frame
 * requests the next. Frames the screen never draws would be wasted SPI traffic. */
static atomic_t s_running;
static atomic_t s_trig_gen;      /* bumped by set_trigger: re-arm with the new settings */
static atomic_t s_force;         /* forced trigger pending */
static atomic_t s_state;         /* enum scope_status while running */
static K_SEM_DEFINE(s_go, 0, 1);
static K_MUTEX_DEFINE(s_lock);   /* guards s_trig and s_latest */
static struct scope_frame s_latest;
static const struct acq_backend *pick(void);
static const struct acq_backend *s_be;   /* last picked; NULL until the first capture */
static struct scope_frame s_work;   /* capture target; copied to s_latest when complete */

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

void scope_acq_kick(void)
{
	atomic_inc(&s_trig_gen);
}

uint32_t scope_acq_started(void)
{
	return (uint32_t)atomic_get(&s_started);
}

void scope_acq_force(void)
{
	atomic_set(&s_force, 1);
	atomic_inc(&s_trig_gen);
}

enum scope_status scope_acq_status(void)
{
	return atomic_get(&s_running) ? (enum scope_status)atomic_get(&s_state) : SCOPE_ST_STOP;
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
	if (s_latest.seq) {
		level = mid_level(&s_latest);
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

/* Gain for acquisition mode (0 single, 1 dual), channel and V/div; unity without stock cal. */
uint16_t scope_acq_cal_gain(unsigned int mode, unsigned int ch, uint16_t mv_per_div)
{
#if defined(CONFIG_AW2_UFM)
	return a2k_cal_gain(persist_stock_cal(), mode, ch, a2k_cal_step(mv_per_div));
#else
	ARG_UNUSED(mode); ARG_UNUSED(ch); ARG_UNUSED(mv_per_div);
	return A2K_CAL_UNITY;
#endif
}

/* aw2 gateware: CH1 on both interleaved slices = stock single-channel mode 0, channel 0.
 * V07 stock capture: dual mode 1. */
uint16_t scope_acq_gain_ch(unsigned int ch)
{
	struct fpga_afe a;
	bool dual = false;

#if defined(CONFIG_AW2_STOCK_FPGA)
	dual = s_be == &acq_stock;
#endif
	return scope_acq_cal_gain(dual, ch, fpga_afe_get(ch, &a) ? FPGA_AFE_DEFAULT.mv_per_div : a.mv_per_div);
}

uint16_t scope_acq_gain(void)
{
	return scope_acq_gain_ch(0);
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

void scope_acq_inject(const struct scope_frame *f)
{
	scope_acq_stop();
	k_mutex_lock(&s_lock, K_FOREVER);
	uint32_t seq = s_latest.seq + 1;

	s_latest = *f;
	s_latest.seq = seq;
	k_mutex_unlock(&s_lock);
}

static uint32_t s_afe_applied = UINT32_MAX;   /* scope_cfg_gen() last pushed to the relays */
static uint32_t s_cap_gen = UINT32_MAX;       /* s_afe_applied / timebase / AWG gen of the last settled frame */
static uint8_t s_cap_tb = UINT8_MAX;
static uint32_t s_cap_awg = UINT32_MAX;
static atomic_val_t s_cap_trig = -1;           /* s_trig_gen of the last settled frame */
/* settings the capture in flight was armed with */
static atomic_t s_arm_trig = ATOMIC_INIT(-1);
static atomic_t s_arm_cfg = ATOMIC_INIT(-1);
static atomic_t s_arm_awg = ATOMIC_INIT(-1);
static atomic_t s_arm_tb = ATOMIC_INIT(-1);

/* Settle by observation (awto-2000#303): after a change, capture without publishing until two
 * consecutive frames agree per enabled channel on min and max (4 codes: extremes of 256 samples at
 * ~1-2 codes rms ADC noise). No mean: it moves with trigger phase on untriggered frames. */
#define SETTLE_TOL_MINMAX 4
/* Max wait per change: base + frames x worst_ms, or SETTLE_MAX_FRAMES captures once past the base (physical
 * settle: relays, offset DAC, AWG filter). The frame cap bounds slow timebases, where worst_ms is loose
 * (awto-2000#303). On expiry: publish the last frame, LOG_WRN. */
#define SETTLE_MAX_BASE_MS   300
#define SETTLE_MAX_FRAMES    4

struct chan_stats {
	uint8_t min, max;
};

static uint32_t settle_max_ms(const struct acq_backend *be, uint8_t tb)
{
	return SETTLE_MAX_BASE_MS + SETTLE_MAX_FRAMES * be->worst_ms(tb);
}

static void frame_stats(const struct scope_frame *f, const struct scope_cfg *cfg, struct chan_stats st[SCOPE_CHANNELS],
			bool use[SCOPE_CHANNELS])
{
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		const uint8_t *d = ch ? f->s2 : f->s;
		unsigned int mn = 255, mx = 0;

		use[ch] = ch == 0 || (cfg->ch[ch].on && f->mv_per_div2);
		for (size_t i = 0; i < FPGA_CAPTURE_DEPTH; i++) {
			mn = MIN(mn, d[i]);
			mx = MAX(mx, d[i]);
		}
		st[ch] = (struct chan_stats){ mn, mx };
	}
}

/* Largest per-channel code difference between two frames' stats, and whether it is within tolerance. */
static bool stats_agree(const struct chan_stats *a, const struct chan_stats *b, const bool use[SCOPE_CHANNELS],
			unsigned int *delta)
{
	bool ok = true;

	*delta = 0;
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		if (!use[ch]) {
			continue;
		}
		unsigned int dmn = abs((int)a[ch].min - b[ch].min), dmx = abs((int)a[ch].max - b[ch].max);

		*delta = MAX(*delta, MAX(dmn, dmx));
		ok = ok && dmn <= SETTLE_TOL_MINMAX && dmx <= SETTLE_TOL_MINMAX;
	}
	return ok;
}

/* Front end or timebase changed since the last settled frame (a stale_start backend spends a capture on it). */
static bool afe_pending(void)
{
	return scope_cfg_gen() != s_cap_gen || scope_acq_get_timebase() != s_cap_tb;
}

/* Any change not yet captured and settled: front end, timebase or AWG output. */
static bool change_pending(void)
{
	return afe_pending() || awg_gen() != s_cap_awg || atomic_get(&s_trig_gen) != s_cap_trig;
}

/* Normal/Single armed with the current settings and waiting for an edge: settled, nothing more is coming. */
static bool armed_waiting(void)
{
	return atomic_get(&s_state) == SCOPE_ST_WAIT && atomic_get(&s_arm_trig) == atomic_get(&s_trig_gen) &&
	       (uint32_t)atomic_get(&s_arm_cfg) == scope_cfg_gen() && (uint32_t)atomic_get(&s_arm_awg) == awg_gen() &&
	       atomic_get(&s_arm_tb) == scope_acq_get_timebase();
}

/* Fresh-frame bound: 2 x (worst_ms + pending relay switching) x 1.25 (a2k_acq_limit_ms), plus for a pending change
 * 1.25 x worst_ms for the discarded capture and 1.25 x the settle max wait. */
static int64_t fresh_limit_ms(const struct acq_backend *be)
{
	uint8_t tb = scope_acq_get_timebase();
	uint32_t worst = be->worst_ms(tb);
	uint32_t afe_ms = scope_cfg_gen() != s_afe_applied ? SCOPE_CHANNELS * be->afe_ms : 0;

	return a2k_acq_limit_ms(worst + afe_ms) +
	       (change_pending() ? ((worst * 5 + 3) / 4 + settle_max_ms(be, tb) * 5 / 4) : 0);
}

/* Wait for a capture begun after the call: the in-flight one finishes, then a new one
 * (fresh_limit_ms). False if none came: a stale frame is never returned as fresh.
 * Normal sweep waiting for a trigger: the forced frame counts, no other capture is coming. */
bool scope_acq_fresh(struct scope_frame *out)
{
	uint32_t seen = 0;
	uint32_t after = (uint32_t)atomic_get(&s_started);
	int64_t t0 = k_uptime_get();
	bool any = scope_acq_latest(out, &seen);

	/* The acq thread picks the backend (its ident read is SPI, too deep for the caller's stack):
	 * allow it two display refreshes at the lowest priority to start its first capture. */
	for (int i = 0; !s_be && scope_acq_running() && i < 2 * SCOPE_ACQ_POLL_MS; i++) {
		k_sem_give(&s_go);
		k_sleep(K_MSEC(1));
	}
	const struct acq_backend *be = s_be;

	if (!be) {
		LOG_WRN("scope_acq: no capture backend (no aw2_gateware, no V07 ident)");
		return any;
	}
	int64_t limit_ms = fresh_limit_ms(be);

	while (scope_acq_running() && !(any && (out->start > after || (out->force && !change_pending() &&
								       atomic_get(&s_state) == SCOPE_ST_WAIT)))) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: no fresh capture in %lld ms (limit %lld ms)",
				k_uptime_get() - t0, limit_ms);
			return false;
		}
		k_sleep(K_MSEC(1));
		any |= scope_acq_latest(out, &seen);
	}
	return any;
}

bool scope_acq_settling(void)
{
	bool busy = s_be && scope_acq_running() && change_pending() && !armed_waiting();

	if (busy) {
		k_sem_give(&s_go);   /* captures run on demand: a poller must keep the settle going */
	}
	return busy;
}

int scope_acq_settle_wait(void)
{
	const struct acq_backend *be = s_be;
	int64_t t0 = k_uptime_get();

	if (!be) {
		return 0;
	}
	const int64_t limit_ms = fresh_limit_ms(be);

	while (scope_acq_running() && change_pending() && !armed_waiting()) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: settle wait for *OPC? %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			return -ETIMEDOUT;
		}
		k_sem_give(&s_go);   /* nobody consuming frames: let the change be captured */
		k_sleep(K_MSEC(WAIT_POLL_MS));
	}
	return 0;
}

bool scope_acq_cancelled(atomic_val_t gen)
{
	return !atomic_get(&s_running) || atomic_get(&s_trig_gen) != gen;
}

void scope_acq_afe(unsigned int ch, struct fpga_afe *afe)
{
	/* volts need a known V/div: latching relays are unknown until first set */
	if (fpga_afe_get(ch, afe)) {
		*afe = FPGA_AFE_DEFAULT;
		if (fpga_afe_apply(ch, afe)) {
			LOG_WRN("scope_acq: default CH%u front end not applied", ch + 1);
		}
	}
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

/* Arm, then wait for the freeze. Returns 0 with *wp set, -EAGAIN if cancelled
 * (caller re-arms), or an SPI error. */
static int capture(const struct fpga_trigger *t, atomic_val_t gen, uint8_t *wp)
{
	uint8_t st = 0;
	int rc = arm(t);

	while (rc == 0) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			return fpga_read(FPGA_REG_WPTRIG, wp, 1);
		}
		if (scope_acq_cancelled(gen)) {
			return -EAGAIN;
		}
		k_sleep(K_MSEC(WAIT_POLL_MS));
	}
	return rc;
}

static int aw2_capture(struct scope_frame *f, atomic_val_t gen)
{
	struct fpga_trigger trig = {
		.edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST,
		.post = FPGA_CAPTURE_DEPTH - 2 - SCOPE_ACQ_TRIG_INDEX, .decim = f->decim,
	};
	struct fpga_afe afe;
	uint8_t wp;

	scope_acq_afe(0, &afe);
	int rc = capture(&trig, gen, &wp);

	if (rc == 0) {
		uint16_t oldest = (wp + trig.post + 2) & (FPGA_CAPTURE_DEPTH - 1);

		rc = fpga_read(FPGA_CAPTURE_BASE + oldest, f->s, sizeof(f->s));
	}
	f->mv_per_div = afe.mv_per_div;
	f->mv_per_div2 = 0;
	f->gain = scope_acq_cal_gain(0, 0, afe.mv_per_div);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	f->ts = a2k_sample_s(f->decim);
	return rc;
}

static float aw2_sample_s(uint8_t tb)
{
	return a2k_sample_s(a2k_tb_decim(a2k_tb_ns[tb], FPGA_CAPTURE_DEPTH));
}

/* <= 2 records (fill + one signal period within a record) plus one status poll. */
static uint32_t aw2_worst_ms(uint8_t tb)
{
	return (uint32_t)ceilf(2.0f * FPGA_CAPTURE_DEPTH * aw2_sample_s(tb) * 1000.0f) + WAIT_POLL_MS;
}

static const struct acq_backend acq_aw2 = {
	.capture = aw2_capture, .sample_s = aw2_sample_s, .worst_ms = aw2_worst_ms,
	.afe_ms = FPGA_AFE_PULSE_MS + FPGA_AFE_SETTLE_MS,
};
/* aw2_gateware answering wins; else the stock V07 design if built in and its ident matches. */
static const struct acq_backend *pick(void)
{
	if (fpga_status()->ok) {
		return &acq_aw2;
	}
#if defined(CONFIG_AW2_STOCK_FPGA)
	if (stock_fpga_v07()) {
		return &acq_stock;
	}
#endif
	return NULL;
}

/* Push the scope_cfg front end to the relays when the configuration changed; CH2 only on V07. */
static void afe_sync(bool dual)
{
	uint32_t g = scope_cfg_gen();

	if (g == s_afe_applied) {
		return;
	}
	for (unsigned int ch = 0; ch < (dual ? 2u : 1u); ch++) {
		struct fpga_afe want, have;

		scope_cfg_afe(ch, &want);
		if (fpga_afe_get(ch, &have) || have.mv_per_div != want.mv_per_div || have.dc != want.dc ||
		    have.bw_limit != want.bw_limit || have.gnd != want.gnd) {
			if (fpga_afe_apply(ch, &want)) {
				LOG_WRN("scope_acq: CH%u front end not applied", ch + 1);
			}
		}
	}
	s_afe_applied = g;
}

/* Trigger sample index for the horizontal position; roll and aw2 gateware stay centred. */
static uint8_t trig_index(const struct acq_backend *be, uint8_t tb, int hpos)
{
	if (be != &acq_stock || tb >= A2K_TB_ROLL_FIRST) {
		return SCOPE_ACQ_TRIG_INDEX;
	}
	float spd = (float)a2k_tb_ns[tb] * 1e-9f / be->sample_s(tb);   /* samples per division */
	const int centre = SCOPE_ACQ_TRIG_INDEX;
	float idx = (float)centre - (float)hpos / (float)SCOPE_HPOS_UNIT * spd;

	return (uint8_t)CLAMP((int)idx, SCOPE_ACQ_TRIG_MIN, SCOPE_ACQ_TRIG_MAX);
}

static void invert(uint8_t *s, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		s[i] = (uint8_t)MIN(256 - s[i], 255);
	}
}

/* Keep capturing (s_work, unpublished) until two consecutive frames agree; the frame in s_work
 * is the first. -EAGAIN if cancelled or the AWG changed under us (restart with the new settings). */
static int settle_frames(const struct acq_backend *be, const struct scope_cfg *cfg, atomic_val_t gen,
			 uint32_t awg_g, int64_t t0)
{
	struct chan_stats prev[SCOPE_CHANNELS], cur[SCOPE_CHANNELS];
	bool use[SCOPE_CHANNELS];
	const uint32_t limit = settle_max_ms(be, s_work.tb);
	unsigned int frames = 1, delta = 0;

	frame_stats(&s_work, cfg, prev, use);
	while (true) {
		int64_t el = k_uptime_get() - t0;

		if (el > limit || (frames >= SETTLE_MAX_FRAMES && el > SETTLE_MAX_BASE_MS)) {
			LOG_WRN("scope_acq: settle expired after %lld ms, %u frames (limit %u ms / %u frames, last delta %u codes)",
				el, frames, limit, SETTLE_MAX_FRAMES, delta);
			return 0;
		}
		if (awg_gen() != awg_g || scope_acq_cancelled(gen) || scope_cfg_gen() != s_afe_applied) {
			return -EAGAIN;   /* settings moved under us: restart with them */
		}
		int rc = be->capture(&s_work, gen);

		if (rc) {
			return rc;
		}
		frames++;
		frame_stats(&s_work, cfg, cur, use);
		if (stats_agree(prev, cur, use, &delta)) {
			LOG_INF("scope_acq: settled in %lld ms, %u frames (tb %u)", k_uptime_get() - t0, frames,
				s_work.tb);
			return 0;
		}
		memcpy(prev, cur, sizeof(prev));
	}
}

static void acq_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (true) {
		k_sem_take(&s_go, K_FOREVER);
		const struct acq_backend *be = atomic_get(&s_running) ? pick() : NULL;

		if (!be) {
			continue;
		}
		s_be = be;
		struct fpga_trigger trig;
		struct scope_cfg cfg;
		atomic_val_t gen = atomic_get(&s_trig_gen);

		afe_sync(be == &acq_stock);
		scope_cfg_get(&cfg);
		k_mutex_lock(&s_lock, K_FOREVER);
		trig = s_trig;
		s_work.tb = be == &acq_stock ? s_tb : MIN(s_tb, A2K_TB_AW2_COUNT - 1);
		k_mutex_unlock(&s_lock);
		s_work.level = trig.level;
		s_work.edge = trig.edge;
		s_work.sweep = be == &acq_stock ? cfg.sweep : SCOPE_SWEEP_AUTO;
		s_work.src = cfg.trig_src;
		s_work.force = atomic_get(&s_force) != 0;
		s_work.roll = be == &acq_stock && s_work.tb >= A2K_TB_ROLL_FIRST;
		s_work.trig_idx = trig_index(be, s_work.tb, cfg.hpos);
		s_work.decim = (uint8_t)MAX(a2k_tb_decim(a2k_tb_ns[s_work.tb], FPGA_CAPTURE_DEPTH), 0);
		s_work.start = (uint32_t)atomic_inc(&s_started) + 1u;
		atomic_set(&s_state, s_work.roll ? SCOPE_ST_ROLL :
			   s_work.sweep == SCOPE_SWEEP_AUTO ? SCOPE_ST_AUTO : SCOPE_ST_WAIT);

		/* first record after a change starts with samples taken under the old settings: discard */
		bool discard = be->stale_start && !s_work.roll && afe_pending();
		bool settle = !s_work.roll && s_work.sweep == SCOPE_SWEEP_AUTO && change_pending();
		uint32_t awg_g = awg_gen();
		int64_t c0 = k_uptime_get();

		atomic_set(&s_arm_cfg, (atomic_val_t)s_afe_applied);
		atomic_set(&s_arm_awg, (atomic_val_t)awg_g);
		atomic_set(&s_arm_tb, s_work.tb);
		atomic_set(&s_arm_trig, gen);
		int rc = discard ? be->capture(&s_work, gen) : 0;
		int64_t c1 = k_uptime_get();

		rc = rc ?: be->capture(&s_work, gen);
		if (k_uptime_get() - c1 > be->worst_ms(s_work.tb) || c1 - c0 > be->worst_ms(s_work.tb)) {
			LOG_WRN("scope_acq: capture %lld ms, discard %lld ms (worst %u ms) rc=%d",
				k_uptime_get() - c1, c1 - c0, be->worst_ms(s_work.tb), rc);
		}
		if (settle && rc == 0) {
			rc = settle_frames(be, &cfg, gen, awg_g, c0);
		}
		if (rc == 0) {
			s_cap_gen = s_afe_applied;
			s_cap_tb = s_work.tb;
			s_cap_awg = awg_g;
			s_cap_trig = gen;
		}
		if (rc) {
			if (rc != -EAGAIN) {
				LOG_WRN("scope_acq: capture failed rc=%d", rc);
				k_sleep(K_MSEC(WAIT_POLL_MS));   /* don't spin on a persistent fault */
			}
			k_sem_give(&s_go);        /* re-arm: new settings, or retry after an error */
			continue;
		}
		if (s_work.force) {
			atomic_set(&s_force, 0);
		}
		k_mutex_lock(&s_lock, K_FOREVER);
		s_work.seq = s_latest.seq + 1;
		s_latest = s_work;
		for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {   /* the copy only: roll keeps raw history */
			uint8_t *d = ch ? s_latest.s2 : s_latest.s;

			if (cfg.ch[ch].coupling == SCOPE_CPL_GND) {   /* the zero line: RANGE 111 offset is uncalibrated (#293) */
				memset(d, A2K_ZERO_CODE, FPGA_CAPTURE_DEPTH);
			} else if (cfg.ch[ch].invert) {
				invert(d, FPGA_CAPTURE_DEPTH);
			}
		}
		k_mutex_unlock(&s_lock);
		if (!s_work.roll && s_work.sweep != SCOPE_SWEEP_AUTO) {
			atomic_set(&s_state, SCOPE_ST_TRIGD);
		}
		if (s_work.sweep == SCOPE_SWEEP_SINGLE && !s_work.roll) {
			scope_acq_stop();
			continue;
		}
	}
}

K_THREAD_DEFINE(scope_acq, ACQ_STACK_SIZE, acq_thread, NULL, NULL, NULL, ACQ_PRIORITY, 0, 0);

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
#include "a2k/dsp/acq_limit.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/meas_all.h"
#include "a2k/dsp/dig_decode.h"
#include "a2k/dsp/ring_reduce.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#if defined(CONFIG_AW2_UFM)
#include "a2k_board/persist.h"
#endif
#if defined(CONFIG_AW2_LEDS)
#include "a2k_board/leds.h"
#endif

LOG_MODULE_REGISTER(scope_acq, LOG_LEVEL_INF);

/* Above the UI (main 6): a render pass must not delay a capture; consumer-paced via s_go, so it can't hog (awto-2000#289). */
#define ACQ_PRIORITY   5
#define ACQ_STACK_SIZE 1448   /* 1.25 x measured peak (kernel thread stacks), awto-2000#292 */

/* Frozen ring, oldest first: oldest = wp + post + 2, trigger at DEPTH - post - 2
 * (rtl/scope_capture.py: trigger cycle writes 1 sample, POST writes post + 1). */
static struct fpga_trigger s_trig = {
	.edge = FPGA_EDGE_RISING, .level = 128, .hyst = SCOPE_ACQ_HYST,
	.post = FPGA_CAPTURE_DEPTH - 2 - SCOPE_ACQ_TRIG_INDEX,
};
static uint8_t s_tb = SCOPE_ACQ_TB_DEFAULT;
static atomic_t s_started;       /* captures begun */

#define WAIT_POLL_MS SCOPE_ACQ_POLL_MS
#define AUTO_MIN_MS 50   /* AUTO force delay floor: a slow edge still wins; the frame rate of an untriggered DC input */
#define WRN_PERIOD_MS 5000   /* over-limit capture warning: once per period, the rest counted (UART backlog slows the next frame) */

/* One capture per displayed frame: start() requests the first, each consumed frame
 * requests the next. Frames the screen never draws would be wasted SPI traffic. */
static atomic_t s_running;
static atomic_t s_trig_gen;      /* bumped by set_trigger: re-arm with the new settings */
static atomic_t s_force;         /* forced trigger pending */
static atomic_t s_mean;          /* meter reading: frames hold means, not (min, max) pairs (awto-2000#341) */
static atomic_t s_state;         /* enum scope_status while running */
static atomic_t s_idle_state;    /* s_state once a capture has waited a refresh without an edge */
static K_SEM_DEFINE(s_go, 0, 1);
static K_MUTEX_DEFINE(s_lock);   /* guards s_trig and s_latest */
static K_MUTEX_DEFINE(s_hw);     /* the capture hardware: the acq thread holds it per capture, the cal path for its whole run */
static struct scope_frame s_latest;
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

/* Position moves the trace in the offset DAC where the channel has a cal zero word; without one it shifts the view. */
/* A higher word raises the code (bench, awto-2000#319). */
#define VPOS_WORD_SIGN 1.0f
static int s_pos_applied[SCOPE_CHANNELS];

int scope_acq_vpos_view(int vpos)
{
#ifdef CONFIG_AW2_UFM
	return persist_cal_scope()->valid ? 0 : vpos;
#else
	return vpos;
#endif
}

int scope_acq_vpos_dac(unsigned int ch)
{
	return ch < SCOPE_CHANNELS ? s_pos_applied[ch] : 0;
}

/* word = zero word + sign * (codes / gain) * words per code; dividing by the gain makes N codes move N corrected codes. */
bool scope_acq_vpos_word(unsigned int ch, int vpos, uint16_t mv_per_div, bool invert, uint16_t *word)
{
#ifdef CONFIG_AW2_UFM
	const struct persist_cal_scope *c = persist_cal_scope();
	const int step = a2k_cal_step(mv_per_div);

	if (!c->valid || ch >= 2 || step < 0 || !c->dac[ch][step]) {
		return false;
	}
	const uint16_t g = c->gain_q15[ch][step] ? c->gain_q15[ch][step] : A2K_CAL_UNITY;
	const float raw = (float)(invert ? -vpos : vpos) * (float)A2K_CAL_UNITY / (float)g;

	*word = (uint16_t)CLAMP(lroundf((float)c->dac[ch][step] + VPOS_WORD_SIGN * raw * a2k_cal_words_per_code(step)),
				0, 0xFFFF);
	return true;
#else
	ARG_UNUSED(ch); ARG_UNUSED(vpos); ARG_UNUSED(mv_per_div); ARG_UNUSED(invert); ARG_UNUSED(word);
	return false;
#endif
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
	if (atomic_set(&s_mean, on) != on) {
		atomic_inc(&s_trig_gen);   /* re-arm: the frames in flight were captured in the other mode */
	}
}

void scope_acq_set_timebase(uint8_t tb)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	s_tb = MIN(tb, A2K_TB_AW2_COUNT - 1);   /* what the capture runs: a larger s_tb never settles (awto-2000#337) */
	k_mutex_unlock(&s_lock);
	atomic_inc(&s_trig_gen);
	scope_persist_touch();
}

uint8_t scope_acq_get_timebase(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	uint8_t tb = s_tb;

	k_mutex_unlock(&s_lock);
	return tb;
}

/* Stored scope cal gain for the channel and range (awto-2000#246); unity until a cal record exists. */
uint16_t scope_acq_cal_gain(unsigned int mode, unsigned int ch, uint16_t mv_per_div)
{
	ARG_UNUSED(mode);
#ifdef CONFIG_AW2_UFM
	const struct persist_cal_scope *c = persist_cal_scope();
	const int step = a2k_cal_step(mv_per_div);

	if (c->valid && ch < 2 && step >= 0 && c->gain_q15[ch][step]) {
		return c->gain_q15[ch][step];
	}
#else
	ARG_UNUSED(ch); ARG_UNUSED(mv_per_div);
#endif
	return A2K_CAL_UNITY;
}

static bool s_trim_off;   /* shell `adcab trim off`: bench A/B against the uncalibrated per-capture balance */

/* ADC B onto ADC A from the cal record, keyed by mode, channel and range; unity / 0 until the cal ran (awto-2000#340). */
void scope_acq_adc_b(unsigned int mode, unsigned int ch, uint16_t mv_per_div, struct a2k_adc_b *t)
{
	*t = (struct a2k_adc_b){ A2K_CAL_UNITY, 0 };
#ifdef CONFIG_AW2_UFM
	const struct persist_cal_scope *c = persist_cal_scope();
	const int step = a2k_cal_step(mv_per_div);

	if (!s_trim_off && mode == 0 && c->valid && ch < 2 && step >= 0 && c->b_gain_q15[ch][step]) {   /* dual mode: not calibrated yet */
		t->g_q15 = c->b_gain_q15[ch][step];
		t->add = c->b_add[ch][step];
	}
#else
	ARG_UNUSED(mode); ARG_UNUSED(ch); ARG_UNUSED(mv_per_div);
#endif
}

uint16_t scope_acq_gain_ch(unsigned int ch)
{
	struct fpga_afe a;

	return scope_acq_cal_gain(0, ch, fpga_afe_get(ch, &a) ? FPGA_AFE_DEFAULT.mv_per_div : a.mv_per_div);
}

uint16_t scope_acq_gain(void)
{
	return scope_acq_gain_ch(0);
}

/* Volts per ADC code of the trigger source at its V/div and probe. */
static float level_v_per_code(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const unsigned int src = scope_acq_trig_src();

	return a2k_volts_per_code(scope_vdiv_mv(c.ch[src].vdiv)) * (float)scope_probe_x(c.ch[src].probe);
}

/* The level is in the corrected codes the position DAC moves, so the position offset is part of the conversion. */
int scope_acq_level_from_volts(float volts, uint8_t *code)
{
	const unsigned int src = scope_acq_trig_src();
	float c = roundf(A2K_ZERO_CODE + scope_acq_vpos_dac(src) + volts / level_v_per_code());

	if (c >= 0 && c <= 255) {
		c = a2k_cal_inv(scope_acq_gain_ch(src), (int)c);
	}
	if (!(c >= SCOPE_ACQ_LEVEL_MIN && c <= SCOPE_ACQ_LEVEL_MAX)) {
		return -ERANGE;
	}
	*code = (uint8_t)c;
	return 0;
}

float scope_acq_level_to_volts(uint8_t code)
{
	const unsigned int src = scope_acq_trig_src();

	return (a2k_cal_fwd(scope_acq_gain_ch(src), code) - A2K_ZERO_CODE - scope_acq_vpos_dac(src)) * level_v_per_code();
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

/* Front end or timebase changed since the last settled frame. */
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

static bool pos_pending(void);
static bool pos_settling(void);
static bool pos_wait(const struct acq_backend *be);
static bool pos_clean(const struct scope_frame *f);
static int64_t fresh_limit_ms(const struct acq_backend *be);

static atomic_t s_pos_gate;   /* newest capture that began inside an offset settle window */
/* Fresh-frame bound: 2 x (worst_ms + pending relay switching) x 1.25 (a2k_acq_limit_ms), plus for a pending change
 * 1.25 x (worst_ms for the discarded capture + one capture straddling the change). */
static int64_t fresh_limit_ms(const struct acq_backend *be)
{
	uint8_t tb = scope_acq_get_timebase();
	uint32_t worst = be->worst_ms(tb);
	uint32_t afe_ms = scope_cfg_gen() != s_afe_applied ? SCOPE_CHANNELS * be->afe_ms : 0;

	return a2k_acq_limit_ms(worst + afe_ms) +
	       (change_pending() ? (2 * worst * 5 + 3) / 4 : 0);
}

/* Wait for a capture begun after the call: the in-flight one finishes, then a new one
 * (fresh_limit_ms). False if none came: a stale frame is never returned as fresh.
 * Normal sweep waiting for a trigger: the forced frame counts, no other capture is coming. */
static bool fresh_raw(struct scope_frame *out)
{
	uint32_t seen = 0;
	uint32_t after = (uint32_t)atomic_get(&s_started);
	int64_t t0 = k_uptime_get();
	bool any = scope_acq_latest(out, &seen);

	/* The acq thread picks the backend (SPI, too deep for the caller's stack):
	 * allow it two display refreshes at the lowest priority to start its first capture. */
	for (int i = 0; !s_be && scope_acq_running() && i < 2 * SCOPE_ACQ_POLL_MS; i++) {
		k_sem_give(&s_go);
		k_sleep(K_MSEC(1));
	}
	const struct acq_backend *be = s_be;

	if (!be) {
		LOG_WRN("scope_acq: no capture backend (no aw2_gateware)");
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

bool scope_acq_fresh(struct scope_frame *out)
{
	bool ok = fresh_raw(out);

	/* a position change still settling: wait it out, then one more capture (it began after the settle window) */
	for (int i = 0; i < 2 && ok && s_be && (pos_pending() || pos_settling() || !pos_clean(out)); i++) {
		(void)pos_wait(s_be);
		ok = fresh_raw(out);
	}
	return ok;
}

bool scope_acq_next(struct scope_frame *out, uint32_t *seen)
{
	const struct acq_backend *be = s_be;
	int64_t t0 = k_uptime_get();

	if (!be) {
		return false;
	}
	const int64_t limit_ms = fresh_limit_ms(be);

	while (scope_acq_running()) {
		if (scope_acq_latest(out, seen) && pos_clean(out)) {   /* hands the capture thread its next go */
			return true;
		}
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: no next frame in %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			return false;
		}
		k_sem_give(&s_go);
		k_sleep(K_MSEC(1));
	}
	return false;
}

bool scope_acq_settling(void)
{
	bool busy = s_be && scope_acq_running() && ((change_pending() && !armed_waiting()) || pos_pending() || pos_settling());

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
	return pos_wait(be) ? 0 : -ETIMEDOUT;
}

bool scope_acq_cancelled(atomic_val_t gen)
{
	return !atomic_get(&s_running) || atomic_get(&s_trig_gen) != gen;
}

int scope_acq_afe(unsigned int ch, struct fpga_afe *afe)
{
	/* volts need a known V/div: latching relays are unknown until first set (or after a failed write) */
	if (fpga_afe_get(ch, afe)) {
		scope_cfg_afe(ch, afe);
		int rc = fpga_afe_apply(ch, afe);

		if (rc) {
			LOG_WRN("scope_acq: CH%u front end not applied", ch + 1);
			return rc;   /* the V/div is unknown: no frame under it */
		}
	}
	return 0;
}

static int arm(const struct fpga_trigger *t)
{
	const uint8_t tcfg[] = { t->edge, t->level, t->hyst };
	const uint8_t go = 1;
	const uint8_t decim = fpga_decim_byte(t);
	int rc = fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));

	rc = rc ?: fpga_write(FPGA_REG_DECIM, &decim, 1);
	const uint8_t post[2] = { t->post, t->post >> 8 };

	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, post, fpga_ring_depth() > FPGA_CAPTURE_DEPTH ? 2 : 1);
	rc = rc ?: fpga_write_pre(t);
	return rc ?: fpga_write(FPGA_REG_CTRL, &go, 1);
}

/* Arm, then wait for the freeze. Returns 0 with *wp set (*forced: FORCE had to fire, no edge ended it), -EAGAIN if
 * cancelled (caller re-arms), or an SPI error. Waiting longer than one refresh shows the sweep's idle state. */
static int capture(const struct fpga_trigger *t, atomic_val_t gen, uint16_t *wp, bool *forced)
{
	uint8_t st = 0;
	const uint8_t off = 0, on = 1;
	const int64_t t0 = k_uptime_get();
	const int64_t t_force = t0 + t->auto_ms;
	const int64_t poll_ms = CLAMP(fpga_capture_window_ms(t) / 8, 1, WAIT_POLL_MS);   /* 1/8 of the expected fill, between one tick and one refresh */
	bool shown = false;
	int rc = fpga_write(FPGA_REG_FORCE, &off, 1);

	*forced = false;
	rc = rc ?: arm(t);
	while (rc == 0) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			uint8_t w[2] = { 0, 0 };

			rc = fpga_read(FPGA_REG_WPTRIG, w, fpga_ring_depth() > FPGA_CAPTURE_DEPTH ? 2 : 1);
			*wp = w[0] | w[1] << 8;
			break;
		}
		if (scope_acq_cancelled(gen)) {
			rc = -EAGAIN;
			break;
		}
		if (rc == 0 && t->auto_ms && !*forced && k_uptime_get() >= t_force) {
			rc = fpga_write(FPGA_REG_FORCE, &on, 1);   /* AUTO: fires once the ring has filled */
			*forced = true;
		}
		if (!shown && k_uptime_get() - t0 >= WAIT_POLL_MS) {
			atomic_set(&s_state, atomic_get(&s_idle_state));   /* no edge within a refresh: AUTO / WAIT */
			shown = true;
		}
		k_sleep(K_MSEC(poll_ms));
	}
	if (*forced) {
		(void)fpga_write(FPGA_REG_FORCE, &off, 1);
	}
	return rc;
}

/* Per-capture even/odd balance: the calibrated B trim (gain, offset) plus the offset that puts this record's means
 * together. A record is accepted when its offset is within IL_MAX_DIFF of the calibrated one. */
#define IL_FRAC_BITS A2K_ADC_FRAC
#define IL_MAX_DIFF  (16 << IL_FRAC_BITS)

static void il_take(struct il_state *st, const struct a2k_adc_b *cal, int32_t diff)
{
	if (diff > cal->add - IL_MAX_DIFF && diff < cal->add + IL_MAX_DIFF) {
		st->bal = diff;
		st->valid = true;
	}
}

void il_balance_apply(uint8_t *d, size_t n, uint16_t start, unsigned int corr, struct il_state *st, const struct a2k_adc_b *cal)
{
	int64_t sum[2] = { 0, 0 };
	uint32_t cnt[2] = { 0, 0 };
	bool clipped = false;

	for (size_t i = 0; i < n; i++) {
		const unsigned int par = (start + i) & 1;

		sum[par] += d[i];
		cnt[par]++;
		clipped |= d[i] == 0 || d[i] == 255;
	}
	if (!clipped && cnt[0] && cnt[1]) {
		il_take(st, cal, a2k_adc_b_balance(cal->g_q15, sum[corr ^ 1], cnt[corr ^ 1], sum[corr], cnt[corr]));
	}
	const struct a2k_adc_b t = { cal->g_q15, st->valid ? st->bal : cal->add };

	for (size_t i = 0; i < n; i++) {
		if (((start + i) & 1) == corr) {
			d[i] = a2k_adc_b_apply(&t, d[i]);
		}
	}
}

/* End of a streamed record: the balance of the parity sums, as il_balance_apply (corr = 1). */
static void il_acc_finish(const struct a2k_il_acc *a, struct il_state *st, const struct a2k_adc_b *cal)
{
	if (!a->clipped && a->cnt[0] && a->cnt[1]) {
		il_take(st, cal, a2k_adc_b_balance(cal->g_q15, a->sum[0], a->cnt[0], a->sum[1], a->cnt[1]));
	}
}

/* MINMAX ring: (min, max) per window. Order each pair so the line from the previous pair's last value is shortest. */
static void minmax_order(uint8_t *s, size_t n)
{
	int prev = (s[0] + s[1]) / 2;

	for (size_t i = 0; i + 1 < n; i += 2) {
		if (abs(prev - s[i]) > abs(prev - s[i + 1])) {
			uint8_t t = s[i];

			s[i] = s[i + 1];
			s[i + 1] = t;
		}
		prev = s[i + 1];
	}
}

/* Ring decimation and ring bytes per frame byte for timebase tb. Frame = 256 bytes around the trigger.
 * Fast steps (old decim < MINMAX_DECIM) and digital mode: one ring byte per frame byte. Else the deepest ring that
 * covers the screen at the lowest decim; k ring bytes per frame byte, (min, max) of 2k bytes per frame byte pair. */
struct aw2_plan {
	uint8_t decim;   /* FPGA_REG_DECIM n */
	uint8_t k;
	uint8_t deff;    /* log2 decimation of the time per channel byte: a2k_sample_s(deff); = decim except dual SAMPLE (decim + 1) */
	bool    mm;      /* dual only: MINMAX ring */
};

/* Ring slice (byte parity) of CH1 in dual mode; CH2 is the other. awto-2000#338 */
#define AW2_DUAL_CH1_PAR 1u
/* Dual: stream bytes per channel the frame can use. The ring has depth / 2 per channel; 4 ring bytes of window alignment slack. */
#define AW2_DUAL_USABLE (((FPGA_RING_DEPTH / 2u - 4u) / FPGA_CAPTURE_DEPTH) * FPGA_CAPTURE_DEPTH)

/* The trigger at the set horizontal position fits the ring: rb ring bytes per frame byte, slack bytes of window alignment. */
static bool plan_fits(uint64_t ns, uint8_t deff, unsigned int k, unsigned int rb, unsigned int slack)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const float spd = (float)ns * 1e-9f / (a2k_sample_s(deff) * (float)k);   /* frame bytes per division */
	const unsigned int shift = (unsigned int)lroundf(fabsf((float)c.hpos) / (float)SCOPE_HPOS_UNIT * spd);

	return (SCOPE_ACQ_TRIG_INDEX + shift) * k * rb + slack <= fpga_ring_depth() / 2u;
}

static struct aw2_plan aw2_plan_dual_d(uint64_t ns, uint8_t d256, uint8_t d)
{
	unsigned int k = 1;
	const bool mm = d >= SCOPE_ACQ_MINMAX_DECIM && fpga_has_minmax() && d256 >= SCOPE_ACQ_MINMAX_DECIM;

	if (!mm) {
		d = MAX(d, 1);   /* a SAMPLE channel byte is 2^(n+1) sample clocks: n = 0 is the fastest */
	}
	if (d256 >= SCOPE_ACQ_MINMAX_DECIM) {
		const uint64_t span = (uint64_t)A2K_HDIV * ns * 1000u / ((uint64_t)A2K_SAMPLE_PS << d);   /* channel bytes across the screen */

		k = (unsigned int)CLAMP((span + FPGA_CAPTURE_DEPTH - 1) / FPGA_CAPTURE_DEPTH, 1, AW2_DUAL_USABLE / FPGA_CAPTURE_DEPTH);
	}
	return (struct aw2_plan){ .decim = mm ? d : (uint8_t)(d - 1), .k = (uint8_t)k, .deff = d, .mm = mm };
}

/* Finest decimation whose depth-sample record spans the screen; the deepest when none does (-1 is not "fastest"). */
static uint8_t tb_decim_deepest(uint64_t ns, uint16_t depth)
{
	const int d = a2k_tb_decim(ns, depth);

	return d < 0 ? A2K_DECIM_MAX : (uint8_t)d;
}

/* The coarsest-free choice: the finest decimation whose ring covers the screen and holds the trigger at the set position. */
static struct aw2_plan aw2_plan_dual(uint8_t tb)
{
	const uint64_t ns = a2k_tb_ns[tb];
	const uint8_t d256 = tb_decim_deepest(ns, FPGA_CAPTURE_DEPTH);
	uint8_t d = d256;

	if (d256 >= SCOPE_ACQ_MINMAX_DECIM && fpga_ring_depth() > FPGA_CAPTURE_DEPTH) {
		d = tb_decim_deepest(ns, AW2_DUAL_USABLE);
	}
	struct aw2_plan p = aw2_plan_dual_d(ns, d256, d);

	while (!plan_fits(ns, p.deff, p.k, 2u, 4u) && d < A2K_DECIM_MAX) {
		p = aw2_plan_dual_d(ns, d256, ++d);
	}
	return p;
}

/* Digital: log2 of base samples per column so 256 columns span the 12 divisions; no register field (the words are decoded on the MCU). */
static uint8_t dig_shift(uint8_t tb)
{
	const uint64_t need_ps = (uint64_t)A2K_HDIV * a2k_tb_ns[tb] * 1000u;
	uint8_t d = 0;

	while (d < DIG_SHIFT_MAX && ((uint64_t)FPGA_CAPTURE_DEPTH * A2K_SAMPLE_PS << d) < need_ps) {
		d++;
	}
	return d;
}

/* Longest digital word, exponent n (2048 << 3n clocks): the smallest that keeps a screen's flat stretches near 256 words. */
static uint8_t dig_cap(uint8_t shift)
{
	return fpga_has_digcap() ? (uint8_t)CLAMP((shift > 12 ? (shift - 12 + 2) / 3 : 1), 1, 4) : 1;
}

/* Edge words the left half screen needs: slow screens (> 15) hold few edges, and the fill must finish within the screen time. */
static unsigned int dig_pre_edges(uint8_t shift)
{
	return fpga_has_digcap() && shift > 15 ? SCOPE_ACQ_DIG_SLOW_PRE_WORDS : SCOPE_ACQ_DIG_PRE_WORDS;
}

/* Flat stretches are cut into cap-length words (2 samples per clock): the words the ring needs for cols columns. */
static unsigned int dig_flat_words(unsigned int cols, uint8_t shift)
{
	const uint64_t cap_samples = 2ull * (2048ull << (3u * dig_cap(shift)));

	return (unsigned int)((((uint64_t)cols << shift) + cap_samples - 1u) / cap_samples);
}

static bool dig_fits(uint8_t shift)
{
	const unsigned int words = 2u * (dig_pre_edges(shift) + SCOPE_ACQ_DIG_POST_WORDS + dig_flat_words(FPGA_CAPTURE_DEPTH, shift) + 2u);

	return words <= fpga_ring_depth();
}

/* Dual digital: one sample per clock, so column n is one clock << (deff - 1). */
static struct aw2_plan aw2_plan_dual_dig(uint8_t tb)
{
	const uint8_t d = MAX(dig_shift(tb), 1);

	return (struct aw2_plan){ .decim = (uint8_t)(d - 1), .k = 1, .deff = d };
}

static struct aw2_plan aw2_plan_for(uint8_t tb, bool dig)
{
	const uint64_t ns = a2k_tb_ns[tb];
	const int d256 = a2k_tb_decim(ns, FPGA_CAPTURE_DEPTH);   /* -1: longer than 256 samples at decim 15 */
	const uint16_t depth = fpga_ring_depth();

	if (dig) {
		return (struct aw2_plan){ .decim = dig_shift(tb), .k = 1, .deff = dig_shift(tb) };
	}
	if (depth == FPGA_CAPTURE_DEPTH || (d256 >= 0 && d256 < SCOPE_ACQ_MINMAX_DECIM)) {
		return (struct aw2_plan){ .decim = (uint8_t)MAX(d256, 0), .k = 1, .deff = (uint8_t)MAX(d256, 0) };
	}
	uint8_t d = (uint8_t)MAX(a2k_tb_decim(ns, depth), 0);
	unsigned int k;

	/* finest decimation whose ring covers the screen; a trigger moved off centre needs more ring either side: coarser */
	while (true) {
		const uint64_t span = (uint64_t)A2K_HDIV * ns * 1000u / ((uint64_t)A2K_SAMPLE_PS << d);   /* ring bytes across the screen */

		k = (unsigned int)CLAMP((span + FPGA_CAPTURE_DEPTH - 1) / FPGA_CAPTURE_DEPTH, 1, depth / FPGA_CAPTURE_DEPTH);
		if (plan_fits(ns, d, k, 1u, 0u) || d >= A2K_DECIM_MAX) {
			break;
		}
		d++;
	}
	return (struct aw2_plan){ .decim = d, .k = (uint8_t)k, .deff = d };
}

/* Capture mode from the channel switches: both on = dual (each ADC half its own channel), else one channel through
 * both halves (FAST route). A one-channel setting with CH1 off captures CH2. */
struct acq_mode {
	bool dual;
	unsigned int ch;   /* single: the channel captured */
};

static struct acq_mode acq_mode_of(const struct scope_cfg *c)
{
	return (struct acq_mode){ .dual = fpga_has_dual() && c->ch[0].on && c->ch[1].on, .ch = (!c->ch[0].on && c->ch[1].on) ? 1u : 0u };
}

static struct acq_mode acq_mode_now(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	return acq_mode_of(&c);
}

unsigned int scope_acq_trig_src(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const struct acq_mode md = acq_mode_of(&c);

	return md.dual ? c.trig_src : md.ch;
}

/* Plan of the current mode (dual or single) for tb. */
static struct aw2_plan aw2_plan_cur(uint8_t tb, bool dig)
{
	if (acq_mode_now().dual) {
		return dig ? aw2_plan_dual_dig(tb) : aw2_plan_dual(tb);
	}
	return aw2_plan_for(tb, dig);
}

static bool aw2_dig(void)
{
	return fpga_digital_wanted() && fpga_has_digital();
}

/* One frame from the ring, chunk by chunk (RAM holds a chunk and the frame, never the ring). */
struct aw2_stream {
	struct a2k_reduce red;
	struct a2k_il_acc acc;
	uint32_t idx;      /* ring index of the next byte */
	uint16_t depth;
	struct a2k_adc_b odd;   /* ADC B's trim: decim 0, k > 1 on the odd ring bytes; MINMAX on both parities (below) */
	bool    odd_on;
	bool    mm_on;     /* MINMAX ring: even address = min, odd = max over both ADCs */
	bool    acc_on;
};

static void aw2_chunk(uint8_t *t, size_t n, void *ctx)
{
	struct aw2_stream *s = ctx;

	if (s->acc_on) {
		a2k_il_acc_add(&s->acc, t, n, s->idx);
	}
	for (size_t i = 0; i < n; i++) {
		if (s->odd_on && ((s->idx + i) & 1)) {
			t[i] = a2k_adc_b_apply(&s->odd, t[i]);
		} else if (s->mm_on) {
			/* the extreme comes from whichever ADC reads further out: the other ADC's equivalent is the true one */
			const uint8_t b = a2k_adc_b_apply(&s->odd, t[i]);

			t[i] = ((s->idx + i) & 1) ? MIN(t[i], b) : MAX(t[i], b);
		}
	}
	a2k_reduce_feed(&s->red, t, n);
	s->idx = (s->idx + n) % s->depth;
}

struct dig_streams {
	struct a2k_dig_stream ds[2];
	unsigned int n;
};

static void dig_feed(uint8_t *c, size_t n, void *ctx)
{
	struct dig_streams *d = ctx;

	for (unsigned int i = 0; i < d->n; i++) {
		a2k_dig_stream_feed(&d->ds[i], c, n);
	}
}

/* Digital thresholds as registers: the Schmitt is level +- hyst, so level = mid and hyst = half the span (raw ADC codes of the source channel). */
struct dig_th {
	uint8_t hi, lo;
};

static int dig_thresholds(struct scope_frame *f, struct fpga_trigger *t, struct dig_th *th)
{
	struct scope_cfg cfg;
	int lo_mv, hi_mv;
	uint8_t lo, hi;

	scope_cfg_get(&cfg);
	scope_dig_mv(&cfg, &lo_mv, &hi_mv);
	if (scope_acq_level_from_volts((float)lo_mv / 1000.0f, &lo) || scope_acq_level_from_volts((float)hi_mv / 1000.0f, &hi) || hi <= lo) {
		return -ERANGE;
	}
	t->level = f->level = (uint8_t)((lo + hi) / 2u);
	t->hyst = (uint8_t)MAX((hi - lo) / 2u, 1u);
	*th = (struct dig_th){ .hi = hi, .lo = lo };
	return 0;
}

/* Digital words -> one level per column. dst2 set: dual words (one sample per clock, CH1 -> dst, CH2 -> dst2), else single (2 samples per clock). */
static int aw2_capture_dig(struct scope_frame *f, uint8_t *dst, uint8_t *dst2, uint16_t oldest, unsigned tw, unsigned lw, uint16_t depth, uint8_t decim, uint8_t *chunk,
			   uint8_t hi, uint8_t lo)
{
	const uint64_t need = (uint64_t)SCOPE_ACQ_TRIG_INDEX << decim;   /* samples before the trigger the first column needs */
	const bool dual = dst2 != NULL;
	unsigned first = tw;
	uint64_t acc = 0;
	int rc = 0;

	a2k_dig_set_format(fpga_has_digcap());

	/* pass 1: backwards from the trigger word until the left edge of the screen is covered */
	while (rc == 0 && first > lw && acc < need) {
		const size_t end = 2u * first;
		size_t n = (size_t)(((oldest + end - 1) & (FPGA_MAX_BURST - 1)) + 1);   /* bytes back to the page start */

		n = MIN(n, end - 2u * lw);
		rc = fpga_ring_read((uint16_t)((oldest + end - n) % depth), chunk, n);
		for (size_t i = n; rc == 0 && i >= 2 && acc < need; i -= 2) {
			acc += a2k_dig_word_samples(&chunk[i - 2]) / (dual ? 2u : 1u);
			first--;
		}
	}
	struct dig_streams d = { .n = dual ? 2u : 1u };

	for (unsigned int i = 0; i < d.n; i++) {
		uint8_t *const out = i ? dst2 : dst;

		if (dual) {   /* CH1 / CH2: the symbol bit of the ring slice each is on */
			a2k_dig_stream_init_dual(&d.ds[i], out, FPGA_CAPTURE_DEPTH, SCOPE_ACQ_TRIG_INDEX, decim, hi, lo, A2K_ZERO_CODE, decim >= 1,
						 -(int64_t)acc, i ? AW2_DUAL_CH1_PAR ^ 1u : AW2_DUAL_CH1_PAR);
		} else {
			a2k_dig_stream_init(&d.ds[i], out, FPGA_CAPTURE_DEPTH, SCOPE_ACQ_TRIG_INDEX, decim, hi, lo, A2K_ZERO_CODE, decim >= 1, -(int64_t)acc);
		}
	}
	/* pass 2: forward from that word to the newest */
	rc = rc ?: fpga_ring_stream((uint16_t)((oldest + 2u * first) % depth), (size_t)depth - 2u * first, chunk, dig_feed, &d);
	for (unsigned int i = 0; i < d.n; i++) {
		a2k_dig_stream_end(&d.ds[i]);
		if (rc == 0 && decim >= 1) {
			minmax_order(i ? dst2 : dst, FPGA_CAPTURE_DEPTH);
		}
	}
	return rc;
}

static void invert(uint8_t *s, size_t n);

/* :WAV:MODE RAW hand-off: the acq thread streams one capture's ring, chunk by chunk, to the requester's thread. */
#define RING_CHUNK_MS 125   /* consumer emits one 256 B chunk: <= TX_STALL_MS (100) of scpi_port.c, x 1.25 */
static struct {
	atomic_t req;           /* 1: a capture started after .after is wanted */
	uint32_t after;
	const uint8_t *buf;
	size_t n;
	uint16_t depth;
	bool end, abort;
	bool dig;
	struct k_sem ready, done;
} s_ring;

static void ring_chunk(uint8_t *t, size_t n, void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_ring.abort) {
		return;
	}
	s_ring.buf = t;
	s_ring.n = n;
	k_sem_give(&s_ring.ready);
	if (k_sem_take(&s_ring.done, K_MSEC(RING_CHUNK_MS)) != 0) {
		s_ring.abort = true;
		LOG_WRN("scope_acq: ring consumer stalled");
	}
}

/* The ring goes out as the ADC wrote it: no cal gain, ADC B trim or invert. */
static void ring_serve(uint16_t oldest, uint16_t depth, bool dig, uint8_t *chunk)
{
	s_ring.depth = depth;
	s_ring.dig = dig;
	s_ring.end = s_ring.abort = false;
	(void)fpga_ring_stream(oldest, depth, chunk, ring_chunk, NULL);
	s_ring.end = true;
	k_sem_give(&s_ring.ready);
	atomic_set(&s_ring.req, 0);
}

static struct il_state s_il[2][10];   /* per channel and range: slice B (odd ring bytes) follows slice A; the balance is MCU-only */

#ifdef CONFIG_SHELL
#include <zephyr/shell/shell.h>

/* adcab: per range, the calibrated ADC B trim and the per-capture offset in use. */
static int cmd_adcab(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	for (unsigned int i = 0; i < ARRAY_SIZE(s_il[0]); i++) {
		static const uint16_t mv[10] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };
		struct a2k_adc_b t;

		for (unsigned int ch = 0; ch < 2; ch++) {
			scope_acq_adc_b(0, ch, mv[i], &t);
			shell_print(sh, "adcab %5u mV ch %u: cal gain %u/32768 add %d/16, capture add %d/16 (%s)", mv[i], ch + 1, t.g_q15,
				    (int)t.add, (int)s_il[ch][i].bal, s_il[ch][i].valid ? "valid" : "none yet");
		}
	}
	return 0;
}

/* adcab cap [frames] [ch 0|1]: forced 512-byte captures at the channel's current range; per-ADC means raw and with the stored trim. */
static int cmd_adcab_cap(const struct shell *sh, size_t argc, char **argv)
{
	const unsigned int frames = argc > 1 ? CLAMP(strtoul(argv[1], NULL, 0), 1, 64) : 20;
	const unsigned int ch = argc > 2 ? CLAMP(strtoul(argv[2], NULL, 0), 0, 1) : 0;
	struct fpga_afe afe;
	struct a2k_adc_b t;
	float a = 0, b = 0, aa = 0, bb = 0, clip = 0;
	const bool was = scope_acq_running();
	int rc = scope_acq_cal_begin();

	if (rc) {
		shell_error(sh, "adcab cap: acq not parked (%d)", rc);
		return rc;
	}
	scope_acq_afe(ch, &afe);
	scope_acq_adc_b(0, ch, afe.mv_per_div, &t);
	for (unsigned int i = 0; i < frames; i++) {
		rc = scope_acq_cal_capture(ch, 512, &aa, &bb);
		if (rc && rc != -ERANGE) {
			break;
		}
		clip += rc == -ERANGE;
		a += aa;
		b += bb;
		rc = 0;
	}
	scope_acq_cal_end();
	if (was) {
		scope_acq_start();
	}
	if (rc) {
		return rc;
	}
	a /= frames;
	b /= frames;
	const float bt = 128.0f + (float)t.g_q15 / 32768.0f * (b - 128.0f) + (float)t.add / 16.0f;

	shell_print(sh, "adcab cap %u mV: A %d B %d B-A %d trimB %d trimB-A %d mcode (%u frames, %u clipped) ch %u", afe.mv_per_div,
		    (int)lroundf(a * 1000.0f), (int)lroundf(b * 1000.0f), (int)lroundf((b - a) * 1000.0f), (int)lroundf(bt * 1000.0f),
		    (int)lroundf((bt - a) * 1000.0f), frames, (unsigned int)clip, ch + 1);
	return 0;
}

/* adcab step <ch 0|1> <pos0> <pos1> [n [gap_ms]]: offset word for position pos0 (codes), 1.5 s hold, then pos1 and n back-to-back forced
 * captures (mean of both ADC halves) timestamped from the write: the DAC tail without the shell round trip (awto-2000#319).
 * Prints "t_us:mcode" pairs. */
#define STEP_MAX 500
static int cmd_adcab_step(const struct shell *sh, size_t argc, char **argv)
{
	static uint32_t s_t[STEP_MAX];
	static int32_t s_m[STEP_MAX];
	const unsigned int ch = CLAMP(strtoul(argv[1], NULL, 0), 0, 1);
	const int p0 = strtol(argv[2], NULL, 0), p1 = strtol(argv[3], NULL, 0);
	struct fpga_afe afe;
	uint16_t w0, w1;
	const unsigned int n = argc > 4 ? CLAMP(strtoul(argv[4], NULL, 0), 1, STEP_MAX) : STEP_MAX;
	const unsigned int gap = argc > 5 ? CLAMP(strtoul(argv[5], NULL, 0), 0, 100) : 0;
	const bool was = scope_acq_running();
	float a, b;
	int rc = scope_acq_cal_begin();

	if (rc) {
		shell_error(sh, "adcab step: acq not parked (%d)", rc);
		return rc;
	}
	scope_acq_afe(ch, &afe);
	if (!scope_acq_vpos_word(ch, p0, afe.mv_per_div, false, &w0) || !scope_acq_vpos_word(ch, p1, afe.mv_per_div, false, &w1)) {
		scope_acq_cal_end();
		shell_error(sh, "adcab step: no cal zero word for the channel and range");
		return -ENOENT;
	}
	(void)fpga_offset_set(ch, w0);
	k_msleep(1500);   /* >> the tail being measured; the word is at w0 before the step */
	const uint32_t c0 = k_cycle_get_32();

	(void)fpga_offset_set(ch, w1);
	unsigned int got = 0;

	for (; got < n; got++) {
		rc = scope_acq_cal_capture(ch, 512, &a, &b);
		if (rc && rc != -ERANGE) {
			break;
		}
		s_t[got] = (uint32_t)k_cyc_to_us_floor64(k_cycle_get_32() - c0);
		s_m[got] = (int32_t)lroundf((a + b) * 500.0f);
		rc = 0;
		k_msleep(gap);
	}
	scope_acq_cal_end();
	if (was) {
		scope_acq_start();
	}
	for (unsigned int i = 0; i < got; i += 8) {
		char ln[160];
		size_t o = 0;

		for (unsigned int j = i; j < MIN(i + 8, got); j++) {
			o += snprintf(ln + o, sizeof(ln) - o, " %u:%d", (unsigned int)s_t[j], (int)s_m[j]);
		}
		shell_print(sh, "adcab step%s", ln);
	}
	shell_print(sh, "adcab step done ch %u pos %d -> %d (word %u -> %u) n %u", ch + 1, p0, p1, w0, w1, got);
	return rc;
}

static int cmd_adcab_trim(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	s_trim_off = !strcmp(argv[1], "off");
	memset(s_il, 0, sizeof(s_il));   /* offsets measured under the other setting */
	shell_print(sh, "adcab trim: %s", s_trim_off ? "off" : "on");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_adcab, SHELL_CMD_ARG(trim, NULL, "trim <on|off>: apply the calibrated B trim (off = bench baseline)", cmd_adcab_trim, 2, 0),
			       SHELL_CMD_ARG(cap, NULL, "cap [frames] [ch]: per-ADC means at the channel's range", cmd_adcab_cap, 1, 2),
			       SHELL_CMD_ARG(step, NULL, "step <ch> <pos0> <pos1> [n]: position step in codes, timestamped captures", cmd_adcab_step, 4, 2),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(adcab, &sub_adcab, "adcab: calibrated ADC B trim and per-capture offset per range (awto-2000#340)", cmd_adcab);
#endif

/* NORMAL / SINGLE wait for an edge (no AUTO force); FORCE fires at once; a source with no channel on free-runs in AUTO. */
static void sweep_apply(struct fpga_trigger *t, const struct scope_frame *f)
{
	if (f->force || (f->src_off && f->sweep == SCOPE_SWEEP_AUTO)) {
		t->auto_ms = 1;
	} else if (f->sweep != SCOPE_SWEEP_AUTO) {
		t->auto_ms = 0;
	}
}

/* The ring freezes centred (post = depth / 2 - 2): depth / 2 ring bytes before the trigger and as many from it on.
 * Trigger indices the frame can take: rb ring bytes per frame byte, slack ring bytes of window alignment. */
static void idx_limits(unsigned int rb, unsigned int slack, int *lo, int *hi)
{
	const int room = (int)(fpga_ring_depth() / 2u) - (int)slack;

	*hi = MIN(SCOPE_ACQ_TRIG_MAX, room / (int)rb);
	*lo = MAX(SCOPE_ACQ_TRIG_MIN, (int)FPGA_CAPTURE_DEPTH - room / (int)rb);
	if (*lo > *hi) {
		*lo = *hi = SCOPE_ACQ_TRIG_INDEX;
	}
}

static int s_hpos_applied;   /* placement of the newest capture, 1/SCOPE_HPOS_UNIT div */

/* Trigger index for hpos (+ = trigger left of centre), clamped to what the ring holds; records what was applied. */
static uint8_t place_trigger(int hpos, uint8_t tb, float ts, unsigned int rb, unsigned int slack)
{
	int lo, hi;

	idx_limits(rb, slack, &lo, &hi);
	const float spd = (float)a2k_tb_ns[tb] * 1e-9f / ts;   /* frame bytes per division */
	const int idx = CLAMP(SCOPE_ACQ_TRIG_INDEX - (int)lroundf((float)hpos / SCOPE_HPOS_UNIT * spd), lo, hi);

	s_hpos_applied = (int)lroundf((float)(SCOPE_ACQ_TRIG_INDEX - idx) * (float)SCOPE_HPOS_UNIT / spd);
	return (uint8_t)idx;
}

int scope_acq_hpos_effective(void)
{
	struct scope_cfg c;
	int lo, hi;

	scope_cfg_get(&c);
	scope_acq_hpos_range(&lo, &hi);
	return CLAMP((int)c.hpos, lo, hi);
}

int scope_acq_hpos_applied(void)
{
	return s_hpos_applied;
}

void scope_acq_hpos_range(int *lo, int *hi)
{
	*lo = *hi = 0;
	if (scope_acq_get_timebase() >= A2K_TB_AW2_ROLL || aw2_dig()) {
		return;   /* roll has no trigger, digital words stay centred */
	}
	*lo = -SCOPE_HPOS_MAX;   /* the plan takes a coarser decimation until the ring holds the position */
	*hi = SCOPE_HPOS_MAX;
}

/* Trigger set-up of a plan (post, pre for the trigger at frame byte idx, decim, mode, AUTO force delay); edge and level are the caller's. */
static void aw2_trig_plan(struct fpga_trigger *trig, struct aw2_plan pl, bool dig, unsigned int idx)
{
	const uint16_t depth = fpga_ring_depth();

	trig->post = depth / 2 - 2;
	trig->decim = pl.decim;
	trig->minmax = pl.decim >= SCOPE_ACQ_MINMAX_DECIM && fpga_has_minmax();
	if (dig) {   /* run-length words: post counts ring bytes, 2 per word, even */
		trig->digital = true;
		trig->minmax = false;
		/* before the trigger: edge words plus the cap-length words a flat left half screen is cut into; after it the same for the right half */
		const uint32_t flat = dig_flat_words(SCOPE_ACQ_TRIG_INDEX, pl.decim);
		const uint32_t flat_r = dig_flat_words(FPGA_CAPTURE_DEPTH - SCOPE_ACQ_TRIG_INDEX, pl.decim);

		trig->post = 2 * (SCOPE_ACQ_DIG_POST_WORDS + flat_r);
		trig->dig_cap = dig_cap(pl.decim);
		trig->pre = fpga_has_pre() ? (uint16_t)MIN(2u * (dig_pre_edges(pl.decim) + flat), (unsigned)(depth - trig->post - 2)) : 0;
	} else if (fpga_has_pre()) {   /* the frame reads idx frame bytes = idx k ring bytes before the trigger */
		trig->pre = (uint16_t)MIN(idx * pl.k, depth / 2u);
	}
	/* AUTO: force once the pre-trigger fill is done (digital: 2 records), floor AUTO_MIN_MS */
	struct fpga_trigger fill = *trig;

	fill.post = 0;
	trig->auto_ms = (uint16_t)MIN(MAX(AUTO_MIN_MS, dig ? 2 * fpga_capture_window_ms(trig) : fpga_capture_window_ms(&fill)), UINT16_MAX);
}

static uint8_t s_chunk[FPGA_MAX_BURST];

/* Per-capture time split, last frame (shell `acq_perf`). */
static struct {
	uint32_t arm_us, read_us, proc_us, n;
} s_perf;

/* Route channel ch (0/1) to both ADC halves (FAST pins), or neither (ch < 0: dual). */
static int fast_route(int ch)
{
	int rc = fpga_fast_set(ch == 0 ? FPGA_FAST_CH2 : FPGA_FAST_CH1, false);

	return rc ?: ch < 0 ? fpga_fast_set(FPGA_FAST_CH1 | FPGA_FAST_CH2, false) : fpga_fast_set(ch ? FPGA_FAST_CH2 : FPGA_FAST_CH1, true);
}

/* Roll (aw2_gateware, steps >= A2K_TB_AW2_ROLL): one point per screen / 256, the mean of a forced decim-15 capture
 * that fills the point's time (bounded by the ring), appended to the history in f->s. */
#define ROLL_DECIM    15
#define ROLL_POST     2
#define ROLL_OVERHEAD_US 3000u   /* arm writes + one poll + page read; the capture itself is n * ROLL_SAMPLE_US */
#define ROLL_SAMPLE_US 131u      /* sample period << ROLL_DECIM */

static int64_t s_roll_next;   /* uptime of the next point */
static int64_t s_roll_last;   /* uptime the previous point began */
static float s_roll_ts;       /* measured seconds per history point */
static uint16_t s_roll_n;     /* real points in the history */
static uint8_t s_roll_tb;     /* settings the history was taken under */
static uint16_t s_roll_mv[2];
static int s_roll_mode = -1;  /* 0 CH1, 1 CH2, 2 both */

struct roll_sum {
	uint32_t sum[2];   /* by channel */
	struct a2k_adc_b b1;   /* dual: CH1's ADC B trim */
	bool dual;
};

static void roll_feed(uint8_t *c, size_t n, void *ctx)
{
	struct roll_sum *r = ctx;

	if (!r->dual) {
		for (size_t i = 0; i < n; i++) {
			r->sum[0] += c[i];
		}
		return;
	}
	const unsigned int even = AW2_DUAL_CH1_PAR == 0u ? 0u : 1u;   /* channel of the even ring bytes (chunks start even) */

	for (size_t i = 0; i + 1 < n; i += 2) {
		r->sum[even] += even == 0u ? a2k_adc_b_apply(&r->b1, c[i]) : c[i];
		r->sum[even ^ 1u] += even == 0u ? c[i + 1] : a2k_adc_b_apply(&r->b1, c[i + 1]);
	}
}

static float roll_point_s(uint8_t tb)
{
	return (float)A2K_HDIV * (float)a2k_tb_ns[tb] * 1e-9f / FPGA_CAPTURE_DEPTH;
}

/* Channel bytes one roll point averages: its time less the bus overhead, at least 8, at most what the ring holds
 * (dual: the ring bytes alternate channels). */
static uint16_t roll_points(uint8_t tb, bool dual)
{
	const uint32_t us = (uint32_t)MIN(roll_point_s(tb) * 1e6f, 1e9f);
	const uint16_t room = (uint16_t)((fpga_ring_depth() - ROLL_POST - 2) / (dual ? 2 : 1));

	return (uint16_t)CLAMP((us > ROLL_OVERHEAD_US ? us - ROLL_OVERHEAD_US : 0) / ROLL_SAMPLE_US, 8, room);
}

/* One real point per capture, appended to the history (one channel, or both on the dual ring); the thread runs the
 * next point at once, so no point is a copy. f->ts is the measured spacing, which is longer than one screen / 256
 * where a point (capture + bus time) can't be had in that time. */
static int aw2_roll(struct scope_frame *f, atomic_val_t gen, bool dual, unsigned int ch)
{
	const float pt = roll_point_s(f->tb);
	const int64_t pt_ms = MAX((int64_t)(pt * 1000.0f), 1);
	const int mode = dual ? 2 : (int)ch;
	const uint16_t n = roll_points(f->tb, dual);
	const uint16_t depth = fpga_ring_depth();
	struct fpga_trigger trig = {
		.edge = FPGA_EDGE_ANY, .level = 128, .hyst = SCOPE_ACQ_HYST, .post = ROLL_POST,
		.decim = dual ? ROLL_DECIM - 1 : ROLL_DECIM, .dual = dual,
		.pre = fpga_has_pre() ? (uint16_t)(dual ? 2u * n : n) : 0, .auto_ms = 1,
	};
	struct roll_sum rs = { .dual = dual };
	struct scope_cfg cfg;
	struct fpga_afe afe[2];
	uint16_t wp;
	bool forced;

	scope_cfg_get(&cfg);
	const int afe_rc = scope_acq_afe(0, &afe[0]) ?: scope_acq_afe(1, &afe[1]);
	const bool reset = !f->roll_primed || s_roll_tb != f->tb || s_roll_mode != mode ||
			   (mode != 1 && s_roll_mv[0] != afe[0].mv_per_div) || (mode != 0 && s_roll_mv[1] != afe[1].mv_per_div) ||
			   k_uptime_get() - s_roll_last > 4 * pt_ms + 2 * (int64_t)WAIT_POLL_MS;   /* stopped for a while: the gap isn't history */

	while (!reset && k_uptime_get() < s_roll_next) {
		if (scope_acq_cancelled(gen)) {
			return -EAGAIN;
		}
		k_sleep(K_MSEC(MIN(s_roll_next - k_uptime_get(), WAIT_POLL_MS)));
	}
	const int64_t t0 = k_uptime_get();
	const uint32_t c0 = k_cycle_get_32();
	int rc = afe_rc ?: fast_route(dual ? -1 : (int)ch);

	rc = rc ?: capture(&trig, gen, &wp, &forced);
	const uint32_t c1 = k_cycle_get_32();
	const uint16_t cnt = trig.pre ? (uint16_t)(dual ? 2u * n : n) : depth;   /* no pre register: the whole ring */

	if (dual) {
		scope_acq_adc_b(0, 0, afe[0].mv_per_div, &rs.b1);
	}
	/* the newest cnt ring bytes ending with the trigger's (dual: its pair, so CH1 stays on its parity) */
	rc = rc ?: fpga_ring_stream((uint16_t)(((dual ? wp & ~1u : wp) + depth - (cnt - (dual ? 2u : 1u))) % depth), cnt, s_chunk, roll_feed, &rs);
	if (rc) {
		return rc;
	}
	const uint16_t per = dual ? cnt / 2 : cnt;   /* channel bytes summed */

	if (reset) {
		memset(f->s, A2K_ZERO_CODE, sizeof(f->s));
		memset(f->s2, A2K_ZERO_CODE, sizeof(f->s2));
		s_roll_n = 0;
		s_roll_ts = pt;
	} else {
		s_roll_ts = 0.75f * s_roll_ts + 0.25f * (float)(t0 - s_roll_last) / 1000.0f;
	}
	for (unsigned int c = 0; c < 2; c++) {
		if (!dual && c != ch) {
			continue;
		}
		uint8_t a = (uint8_t)((rs.sum[dual ? c : 0] + per / 2) / per);
		uint8_t *const dst = c ? f->s2 : f->s;

		a2k_cal_apply(scope_acq_cal_gain(0, c, afe[c].mv_per_div), &a, 1);
		memmove(dst, dst + 1, FPGA_CAPTURE_DEPTH - 1);
		dst[FPGA_CAPTURE_DEPTH - 1] = a;
	}
	s_roll_n = (uint16_t)MIN(s_roll_n + 1, FPGA_CAPTURE_DEPTH);
	f->valid_from = (uint8_t)(FPGA_CAPTURE_DEPTH - s_roll_n);
	f->roll_primed = true;
	s_roll_tb = f->tb;
	s_roll_mode = mode;
	s_roll_mv[0] = afe[0].mv_per_div;
	s_roll_mv[1] = afe[1].mv_per_div;
	s_roll_last = t0;
	s_roll_next = MAX(reset ? t0 + pt_ms : s_roll_next + pt_ms, k_uptime_get());   /* late: the next point starts now */
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = mode == 0 ? 0 : afe[1].mv_per_div;
	f->gain = mode == 1 ? A2K_CAL_UNITY : scope_acq_cal_gain(0, 0, afe[0].mv_per_div);
	f->gain2 = mode == 0 ? A2K_CAL_UNITY : scope_acq_cal_gain(0, 1, afe[1].mv_per_div);
	f->have = mode == 2 ? 3u : mode == 1 ? 2u : (cfg.ch[0].on ? 1u : 0u);
	f->ts = s_roll_ts;
	f->ring_ts = 0;
	f->decim = 0;
	f->pairs = false;
	f->trig_idx = SCOPE_ACQ_TRIG_INDEX;
	f->triggered = false;
	s_hpos_applied = 0;
	s_perf.arm_us = k_cyc_to_us_floor32(c1 - c0);
	s_perf.read_us = k_cyc_to_us_floor32(k_cycle_get_32() - c1);
	s_perf.proc_us = 0;
	s_perf.n++;
	return 0;
}

/* One channel through both ADC halves (interleaved, 250 MSa/s), into f->s (ch 0) or f->s2 (ch 1). */
static int aw2_capture_single(struct scope_frame *f, atomic_val_t gen, unsigned int ch)
{
	uint8_t *const dst = ch ? f->s2 : f->s;
	const uint16_t depth = fpga_ring_depth();
	const bool dig = aw2_dig();
	const struct aw2_plan pl = aw2_plan_for(f->tb, dig);
	struct fpga_trigger trig = { .edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST };
	uint8_t *const chunk = s_chunk;
	struct scope_cfg cfg;

	if (f->roll && !dig) {
		return aw2_roll(f, gen, false, ch);
	}
	struct dig_th dth = { 0 };

	if (dig && (!dig_fits(pl.deff) || dig_thresholds(f, &trig, &dth))) {
		return -ERANGE;
	}
	f->roll_primed = false;
	scope_cfg_get(&cfg);
	const float ts = a2k_sample_s(pl.deff) * pl.k;
	const unsigned int idx = dig ? SCOPE_ACQ_TRIG_INDEX : place_trigger(cfg.hpos, f->tb, ts, pl.k, 0);

	if (dig) {
		s_hpos_applied = 0;
	}
	aw2_trig_plan(&trig, pl, dig, idx);
	sweep_apply(&trig, f);
	const bool mean = atomic_get(&s_mean) && !dig && (pl.decim >= 1 || pl.k > 1);   /* decim 0 is already point samples */

	if (mean) {
		trig.minmax = false;   /* subsampled A: point samples, so their mean is the signal's */
	}
	struct fpga_afe afe;
	uint16_t wp;
	bool forced;

	const int afe_rc = scope_acq_afe(ch, &afe);   /* unapplied front end: no frame */
	struct il_state *st = &s_il[ch][CLAMP(a2k_cal_step(afe.mv_per_div), 0, 9)];
	struct a2k_adc_b adc_cal;

	scope_acq_adc_b(0, ch, afe.mv_per_div, &adc_cal);
	const uint32_t t0 = k_cycle_get_32();
	int rc = afe_rc ?: fast_route((int)ch);   /* both ADCs on the channel: aw2 pairs are one channel */

	rc = rc ?: capture(&trig, gen, &wp, &forced);
	const uint32_t t1 = k_cycle_get_32();

	if (rc == 0) {
		const uint16_t oldest = (wp + trig.post + 2) % depth;

		if (atomic_get(&s_ring.req) && f->start > s_ring.after) {
			ring_serve(oldest, depth, dig, chunk);
		}

		if (dig) {   /* edge words -> one level per column, trigger word at the trigger column */
			const unsigned tw = (depth - trig.post - 2) / 2;   /* trigger word, counted from the oldest */

			rc = aw2_capture_dig(f, dst, NULL, oldest, tw, trig.pre ? tw - trig.pre / 2 : 0, depth, pl.decim, chunk, dth.hi, dth.lo);
		} else {
			/* the trigger sits depth / 2 ring bytes after the oldest, at frame byte idx: byte 0 is idx k before it */
			const uint16_t first = (uint16_t)((oldest + depth / 2 - idx * pl.k) % depth);
			const struct a2k_adc_b cur = { adc_cal.g_q15, st->valid ? st->bal : adc_cal.add };
			struct aw2_stream as = { .depth = depth, .idx = first, .odd = cur,
						 .acc_on = pl.decim == 0 && pl.k > 1 && fpga_il_enabled() };

			if (mean) {
				a2k_reduce_init_mean(&as.red, dst, FPGA_CAPTURE_DEPTH, pl.k);
			} else {
				a2k_reduce_init(&as.red, dst, FPGA_CAPTURE_DEPTH, pl.k);
			}
			as.mm_on = trig.minmax && fpga_il_enabled();   /* B's offset: the last decim 0 record of this range, else the cal */
			as.odd_on = as.acc_on;
			rc = fpga_ring_stream(first, (size_t)FPGA_CAPTURE_DEPTH * pl.k, chunk, aw2_chunk, &as);
			a2k_reduce_end(&as.red, A2K_ZERO_CODE);
			if (rc == 0 && !mean && (trig.minmax || pl.k > 1)) {
				minmax_order(dst, FPGA_CAPTURE_DEPTH);
			}
			if (rc == 0 && as.acc_on) {
				il_acc_finish(&as.acc, st, &adc_cal);
			} else if (rc == 0 && pl.decim == 0 && fpga_il_enabled()) {   /* decim > 0 SAMPLE repeats slice A, the reference: nothing to correct */
				il_balance_apply(dst, FPGA_CAPTURE_DEPTH, first, 1, st, &adc_cal);
			}
		}
	}
	const uint32_t t2 = k_cycle_get_32();

	f->decim = pl.decim;
	f->trig_idx = (uint8_t)idx;
	f->triggered = rc == 0 && !forced && !f->src_off;
	f->valid_from = 0;
	f->pairs = !mean && (trig.minmax || pl.k > 1 || (dig && pl.decim >= 1));
	const uint16_t gain = scope_acq_cal_gain(0, ch, afe.mv_per_div);

	a2k_cal_apply(gain, dst, FPGA_CAPTURE_DEPTH);
	if (ch == 0) {
		f->mv_per_div = afe.mv_per_div;
		f->mv_per_div2 = 0;
		f->gain = gain;
		f->have = cfg.ch[0].on ? 1u : 0u;   /* both off: the ring holds an unused input */
	} else {   /* CH1 is off: it has no data (have), only its V/div for the display */
		struct fpga_afe a0;

		scope_acq_afe(0, &a0);
		f->mv_per_div = a0.mv_per_div;
		f->mv_per_div2 = afe.mv_per_div;
		f->gain = A2K_CAL_UNITY;
		f->gain2 = gain;
		f->have = 2u;
	}
	f->ts = a2k_sample_s(pl.decim) * pl.k;
	f->ring_ts = a2k_sample_s(pl.decim);
	s_perf.arm_us = k_cyc_to_us_floor32(t1 - t0);
	s_perf.read_us = k_cyc_to_us_floor32(t2 - t1);
	s_perf.proc_us = k_cyc_to_us_floor32(k_cycle_get_32() - t2);
	s_perf.n += rc == 0;   /* completed captures */
	return rc;
}

/* Dual: ring bytes alternate CH1 / CH2 (one pair per window at 125 MSa/s >> n; MINMAX: (min, min), (max, max) entries).
 * Each channel's bytes (one ring parity) are the same stream a single channel's ring gives, reduced the same way. */
struct dual_stream {
	struct a2k_reduce red[2];   /* by ring byte parity */
	struct a2k_adc_b b1;        /* CH1 sits on ADC B: its calibrated trim onto A (the single-channel cal's reference) */
};

static void dual_chunk(uint8_t *t, size_t n, void *ctx)
{
	static uint8_t par[2][FPGA_MAX_BURST / 2];
	struct dual_stream *d = ctx;

	for (size_t i = 0; i + 1 < n; i += 2) {
		par[0][i / 2] = t[i];
		par[1][i / 2] = t[i + 1];
		par[AW2_DUAL_CH1_PAR][i / 2] = a2k_adc_b_apply(&d->b1, par[AW2_DUAL_CH1_PAR][i / 2]);
	}
	a2k_reduce_feed(&d->red[0], par[0], n / 2);
	a2k_reduce_feed(&d->red[1], par[1], n / 2);
}

static int aw2_capture_dual(struct scope_frame *f, atomic_val_t gen, const struct scope_cfg *cfg)
{
	const uint16_t depth = fpga_ring_depth();
	const struct aw2_plan pl = aw2_plan_dual(f->tb);
	const unsigned int c1p = AW2_DUAL_CH1_PAR, c2p = c1p ^ 1u;
	struct fpga_trigger trig = {
		.edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST,
		.post = depth / 2 - 2, .decim = pl.decim, .minmax = pl.mm, .dual = true,
		.tsel_b = (cfg->trig_src ? c2p : c1p) == 1u,
	};
	uint8_t *const chunk = s_chunk;
	struct fpga_afe afe[2];
	uint16_t wp;
	bool forced;

	f->roll_primed = false;
	const unsigned int idx = place_trigger(cfg->hpos, f->tb, a2k_sample_s(pl.deff) * pl.k, 2u * pl.k, 4u);

	/* the frame reads 256 k channel bytes = 512 k ring bytes, 2 idx k of them before the trigger (+ 4 of window slack) */
	trig.pre = fpga_has_pre() ? (uint16_t)(2u * idx * pl.k + 4u) : 0;
	struct fpga_trigger fill = trig;

	fill.post = 0;
	trig.auto_ms = MAX(AUTO_MIN_MS, fpga_capture_window_ms(&fill));
	sweep_apply(&trig, f);
	const int afe_rc = scope_acq_afe(0, &afe[0]) ?: scope_acq_afe(1, &afe[1]);
	const uint32_t t0 = k_cycle_get_32();
	int rc = afe_rc ?: fast_route(-1);

	rc = rc ?: capture(&trig, gen, &wp, &forced);
	const uint32_t t1 = k_cycle_get_32();

	if (rc == 0) {
		const uint16_t adj = pl.mm ? (wp & 2u) : 0u;   /* MINMAX windows start on a multiple of 4 ring bytes */
		const uint16_t first = (uint16_t)((wp + depth - (uint16_t)(2u * idx * pl.k) - adj) % depth);
		struct dual_stream ds;

		scope_acq_adc_b(0, 0, afe[0].mv_per_div, &ds.b1);
		if (atomic_get(&s_ring.req) && f->start > s_ring.after) {
			f->mv_per_div = afe[0].mv_per_div;
			f->mv_per_div2 = afe[1].mv_per_div;
			ring_serve((wp + depth / 2) % depth, depth, false, chunk);   /* oldest = trigger + post + 2 */
		}
		a2k_reduce_init(&ds.red[c1p], f->s, FPGA_CAPTURE_DEPTH, pl.k);
		a2k_reduce_init(&ds.red[c2p], f->s2, FPGA_CAPTURE_DEPTH, pl.k);
		rc = fpga_ring_stream(first, 2u * FPGA_CAPTURE_DEPTH * pl.k, chunk, dual_chunk, &ds);
		a2k_reduce_end(&ds.red[0], A2K_ZERO_CODE);
		a2k_reduce_end(&ds.red[1], A2K_ZERO_CODE);
		if (rc == 0 && (pl.mm || pl.k > 1)) {
			minmax_order(f->s, FPGA_CAPTURE_DEPTH);
			minmax_order(f->s2, FPGA_CAPTURE_DEPTH);
		}
	}
	const uint32_t t2 = k_cycle_get_32();

	f->decim = pl.deff;
	f->trig_idx = (uint8_t)idx;
	f->triggered = rc == 0 && !forced && !f->src_off;
	f->valid_from = 0;
	f->have = 3u;
	f->pairs = pl.mm || pl.k > 1;
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->gain = scope_acq_cal_gain(1, 0, afe[0].mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, afe[1].mv_per_div);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	a2k_cal_apply(f->gain2, f->s2, sizeof(f->s2));
	f->ts = a2k_sample_s(pl.deff) * pl.k;
	f->ring_ts = pl.mm ? a2k_sample_s(pl.decim) / 2.0f : a2k_sample_s(pl.decim);
	s_perf.arm_us = k_cyc_to_us_floor32(t1 - t0);
	s_perf.read_us = k_cyc_to_us_floor32(t2 - t1);
	s_perf.proc_us = k_cyc_to_us_floor32(k_cycle_get_32() - t2);
	s_perf.n += rc == 0;   /* completed captures */
	return rc;
}

/* Dual digital: both channels' Schmitt bits as run-length words, one sample per clock; the trigger word is centred like single digital. */
static int aw2_capture_dual_dig(struct scope_frame *f, atomic_val_t gen, const struct scope_cfg *cfg)
{
	const uint16_t depth = fpga_ring_depth();
	const struct aw2_plan pl = aw2_plan_dual_dig(f->tb);

	if (!dig_fits(pl.deff)) {
		return -ERANGE;   /* the ring can't hold the flat words of the screen: no frame rather than a wrong time scale */
	}
	const struct aw2_plan tp = { .decim = pl.deff, .k = 1, .deff = pl.deff };   /* trigger plan: pre words in base sample units */
	struct fpga_trigger trig = { .edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST, .dual = true,
				     .tsel_b = (cfg->trig_src ? (AW2_DUAL_CH1_PAR ^ 1u) : AW2_DUAL_CH1_PAR) == 1u };
	uint8_t *const chunk = s_chunk;
	struct fpga_afe afe[2];
	struct dig_th dth;
	uint16_t wp;
	bool forced;

	if (dig_thresholds(f, &trig, &dth)) {
		return -ERANGE;
	}
	f->roll_primed = false;
	s_hpos_applied = 0;
	aw2_trig_plan(&trig, tp, true, SCOPE_ACQ_TRIG_INDEX);
	sweep_apply(&trig, f);
	const int afe_rc = scope_acq_afe(0, &afe[0]) ?: scope_acq_afe(1, &afe[1]);
	const uint32_t t0 = k_cycle_get_32();
	int rc = afe_rc ?: fast_route(-1);

	rc = rc ?: capture(&trig, gen, &wp, &forced);
	const uint32_t t1 = k_cycle_get_32();

	if (rc == 0) {
		const uint16_t oldest = (wp + trig.post + 2) % depth;
		const unsigned tw = (depth - trig.post - 2) / 2;   /* trigger word, counted from the oldest */

		if (atomic_get(&s_ring.req) && f->start > s_ring.after) {
			f->mv_per_div = afe[0].mv_per_div;
			f->mv_per_div2 = afe[1].mv_per_div;
			ring_serve(oldest, depth, true, chunk);
		}
		rc = aw2_capture_dig(f, f->s, f->s2, oldest, tw, trig.pre ? tw - trig.pre / 2 : 0, depth, pl.decim, chunk, dth.hi, dth.lo);
	}
	const uint32_t t2 = k_cycle_get_32();

	f->decim = pl.deff;
	f->trig_idx = SCOPE_ACQ_TRIG_INDEX;
	f->triggered = rc == 0 && !forced && !f->src_off;
	f->valid_from = 0;
	f->have = 3u;
	f->pairs = pl.decim >= 1;
	f->mv_per_div = afe[0].mv_per_div;
	f->mv_per_div2 = afe[1].mv_per_div;
	f->gain = scope_acq_cal_gain(1, 0, afe[0].mv_per_div);
	f->gain2 = scope_acq_cal_gain(1, 1, afe[1].mv_per_div);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	a2k_cal_apply(f->gain2, f->s2, sizeof(f->s2));
	f->ts = a2k_sample_s(pl.deff);
	f->ring_ts = a2k_sample_s(pl.deff);
	s_perf.arm_us = k_cyc_to_us_floor32(t1 - t0);
	s_perf.read_us = k_cyc_to_us_floor32(t2 - t1);
	s_perf.proc_us = k_cyc_to_us_floor32(k_cycle_get_32() - t2);
	s_perf.n += rc == 0;   /* completed captures */
	return rc;
}

static int aw2_capture(struct scope_frame *f, atomic_val_t gen)
{
	struct scope_cfg cfg;

	scope_cfg_get(&cfg);
	const struct acq_mode md = acq_mode_of(&cfg);

	if (md.dual && aw2_dig()) {
		return aw2_capture_dual_dig(f, gen, &cfg);
	}
	if (md.dual) {
		return f->roll ? aw2_roll(f, gen, true, 0) : aw2_capture_dual(f, gen, &cfg);
	}
	return aw2_capture_single(f, gen, md.ch);
}

static float aw2_sample_s(uint8_t tb)
{
	const struct aw2_plan pl = aw2_plan_cur(tb, aw2_dig());

	return a2k_sample_s(pl.deff) * pl.k;
}

/* One ring page read x 1.25 (`fpga ring`, docs/hantek/fpga-spi-v2.md step 4). Digital reads up to 3 passes. */
#define AW2_PAGE_US 360u
#define AW2_DIG_WORST_MS 1000u
#define AW2_ARM_MS 2u   /* arm writes + status poll over SPI */

/* AUTO: the force delay (>= fill), the post part after it, the frame's pages, the arm writes and one poll step.
 * Roll: the point interval plus the point capture. */
static uint32_t aw2_worst_ms(uint8_t tb)
{
	const bool dual = acq_mode_now().dual;
	const bool dig = aw2_dig();
	const struct aw2_plan pl = aw2_plan_cur(tb, dig);

	if (dig) {   /* the ring fills with edges, not samples: pre + post words need many periods, so slow signals need a long wait (docs/hantek/code-facts-app-lib.md) */
		struct fpga_trigger t = { 0 };

		aw2_trig_plan(&t, pl, true, SCOPE_ACQ_TRIG_INDEX);
		return MAX(AW2_DIG_WORST_MS, (uint32_t)t.auto_ms + (uint32_t)fpga_capture_window_ms(&t)) +
		       (fpga_ring_depth() / FPGA_MAX_BURST) * AW2_PAGE_US * 3u / 1000u;
	}
	if (tb >= A2K_TB_AW2_ROLL) {
		const uint32_t fill_us = roll_points(tb, dual) * ROLL_SAMPLE_US;

		return (uint32_t)ceilf(roll_point_s(tb) * 1000.0f) + (fill_us + ROLL_OVERHEAD_US) / 1000u + 1u + WAIT_POLL_MS;
	}
	struct fpga_trigger t = { 0 };

	aw2_trig_plan(&t, pl, false, SCOPE_ACQ_TRIG_MAX);
	if (dual) {
		t.minmax = pl.mm;
		t.dual = true;
		t.pre = fpga_has_pre() ? (uint16_t)(FPGA_CAPTURE_DEPTH * pl.k + 4u) : 0;
		t.auto_ms = MAX(AUTO_MIN_MS, fpga_capture_window_ms(&(struct fpga_trigger){ .pre = t.pre, .decim = t.decim, .minmax = t.minmax, .dual = true }));
	}
	const uint32_t post_ms = (uint32_t)ceilf((float)t.post * a2k_sample_s(pl.decim) * 1000.0f);
	const uint32_t read_ms = ((uint32_t)pl.k + 1u) * AW2_PAGE_US / 1000u + 1u;
	const uint32_t poll_ms = (uint32_t)CLAMP(fpga_capture_window_ms(&t) / 8, 1, WAIT_POLL_MS);

	return t.auto_ms + post_ms + read_ms + AW2_ARM_MS + poll_ms;
}

static const struct acq_backend acq_aw2 = {
	.capture = aw2_capture, .sample_s = aw2_sample_s, .worst_ms = aw2_worst_ms,
	.afe_ms = FPGA_AFE_PULSE_MS + FPGA_AFE_SETTLE_MS,
};
int scope_acq_ring(scope_ring_fn fn, void *ctx)
{
	if (!s_be || s_be != &acq_aw2 || fpga_ring_depth() <= FPGA_CAPTURE_DEPTH || scope_acq_get_timebase() >= A2K_TB_AW2_ROLL) {
		return -ENOTSUP;   /* roll points never fill the ring */
	}
	(void)pos_wait(s_be);   /* the capture below begins after a position settle */
	k_sem_reset(&s_ring.ready);
	k_sem_reset(&s_ring.done);
	s_ring.after = (uint32_t)atomic_get(&s_started);
	atomic_set(&s_ring.req, 1);

	const int64_t limit_ms = fresh_limit_ms(s_be);
	int64_t t_ms = limit_ms;
	int n_chunks = 0;

	while (true) {
		k_sem_give(&s_go);
		if (k_sem_take(&s_ring.ready, K_MSEC(MIN(t_ms, (int64_t)WAIT_POLL_MS))) != 0) {
			t_ms -= WAIT_POLL_MS;
			if (t_ms <= 0 || !scope_acq_running()) {
				atomic_set(&s_ring.req, 0);
				LOG_WRN("scope_acq: no ring capture in %lld ms (limit %lld ms)", limit_ms - t_ms, limit_ms);
				return n_chunks ? -EIO : -ETIMEDOUT;
			}
			continue;
		}
		if (s_ring.end) {
			break;
		}
		fn(s_ring.buf, s_ring.n, ctx);
		n_chunks++;
		t_ms = RING_CHUNK_MS;
		k_sem_give(&s_ring.done);
	}
	return s_ring.abort ? -EIO : s_ring.depth;
}

/* aw2_gateware answering is the only backend. */
static const struct acq_backend *pick(void)
{
	return fpga_status()->ok ? &acq_aw2 : NULL;
}

/* Offset DAC settle (FPGA_OFFSET_SETTLE_MS, awto-2000#319): the display never waits; SCPI measurement / waveform queries and *OPC?
 * wait until the position is applied and settled, then take a frame captured after that. */
static int32_t s_pos_seen[SCOPE_CHANNELS] = { INT32_MIN, INT32_MIN };   /* vpos each channel's word was last synced for */
static uint32_t s_pos_write_ms;                                          /* k_uptime_get_32() of the last offset word write */
static bool s_pos_written;

static bool pos_settling(void)
{
	return s_pos_written && (uint32_t)(k_uptime_get_32() - s_pos_write_ms) < FPGA_OFFSET_SETTLE_MS;
}

/* A position change in scope_cfg the capture thread has not applied yet. */
static bool pos_pending(void)
{
	struct scope_cfg cfg;

	if (!scope_acq_running()) {
		return false;   /* a stopped scope applies at its next start */
	}
	scope_cfg_get(&cfg);
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		if (cfg.ch[ch].vpos != s_pos_seen[ch]) {
			return true;
		}
	}
	return false;
}

/* Blocks until the pending position is applied and its settle time has passed. False on the fresh_limit_ms bound. */
static bool pos_wait(const struct acq_backend *be)
{
	const int64_t t0 = k_uptime_get();
	const int64_t limit_ms = fresh_limit_ms(be);

	while (pos_pending() || pos_settling()) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: position settle wait %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			return false;
		}
		k_sem_give(&s_go);   /* the capture thread applies the change on its next capture */
		k_sleep(K_MSEC(1));
	}
	return true;
}

/* The newest frame began after the last settle window. */
static bool pos_clean(const struct scope_frame *f)
{
	return f->start > (uint32_t)atomic_get(&s_pos_gate);
}

bool scope_acq_latest_clean(struct scope_frame *out)
{
	const struct acq_backend *be = s_be;
	uint32_t seen = 0;
	bool any = scope_acq_latest(out, &seen);

	if (!be || !scope_acq_running() || !(pos_pending() || pos_settling() || (any && !pos_clean(out)))) {
		return any;
	}
	const int64_t t0 = k_uptime_get();
	const int64_t limit_ms = fresh_limit_ms(be);

	(void)pos_wait(be);
	seen = 0;
	any = scope_acq_latest(out, &seen);
	while (scope_acq_running() && !(any && pos_clean(out))) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: no frame after the position settle in %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			break;
		}
		k_sem_give(&s_go);
		k_sleep(K_MSEC(1));
		seen = 0;
		any |= scope_acq_latest(out, &seen);
	}
	return any;
}

/* Offset DAC for the channel's position. applied: fpga_afe_apply() just wrote the zero word. */
static void pos_sync(unsigned int ch, const struct scope_cfg *cfg, bool applied)
{
	static int32_t s_word[SCOPE_CHANNELS] = { -1, -1 };
	static uint32_t s_gen[SCOPE_CHANNELS];
	struct fpga_afe have;
	uint16_t w;
	int vpos = cfg->ch[ch].vpos;

	s_pos_applied[ch] = 0;
	s_pos_seen[ch] = vpos;
	if (fpga_afe_get(ch, &have)) {
		return;
	}
	if (!scope_acq_vpos_word(ch, vpos, have.mv_per_div, cfg->ch[ch].invert, &w)) {
		/* CH2's offset pin is high-Z until a word is written (the ADC then sits on a rail); CH1's PWM runs from reset */
		const int step = a2k_cal_step(have.mv_per_div);

		if (ch == 0 || step < 0) {
			return;
		}
		w = cal_nominal_word((unsigned int)step);
		vpos = 0;   /* no cal: position stays a view shift */
	}
	if (fpga_offset_gen(ch) != s_gen[ch] || applied) {   /* another writer moved the word */
		s_pos_write_ms = k_uptime_get_32();
		s_pos_written = true;
	}
	if (!(applied && vpos == 0) && (w != s_word[ch] || fpga_offset_gen(ch) != s_gen[ch])) {
		if (fpga_offset_set(ch, w)) {
			LOG_WRN("scope_acq: CH%u position not applied", ch + 1);
			return;
		}
		s_pos_write_ms = k_uptime_get_32();
		s_pos_written = true;
	}
	s_word[ch] = w;
	s_gen[ch] = fpga_offset_gen(ch);
	s_pos_applied[ch] = vpos;
}

/* Push the scope_cfg front end of both channels to the relays when the configuration changed. */
static void afe_sync(void)
{
	uint32_t g = scope_cfg_gen();
	struct fpga_afe want, have;
	struct scope_cfg cfg;
	bool applied = false, applied1 = false;

	if (g == s_afe_applied) {
		return;
	}
	scope_cfg_get(&cfg);
	scope_cfg_afe(0, &want);
	if (fpga_afe_get(0, &have) || have.mv_per_div != want.mv_per_div || have.dc != want.dc ||
	    have.bw_limit != want.bw_limit || have.gnd != want.gnd || have.off != want.off) {
		applied = true;
		if (fpga_afe_apply(0, &want)) {
			LOG_WRN("scope_acq: CH1 front end not applied");
		}
	}
	scope_cfg_afe(1, &want);
	if ((fpga_afe_get(1, &have) || have.mv_per_div != want.mv_per_div || have.dc != want.dc ||
	     have.bw_limit != want.bw_limit || have.gnd != want.gnd || have.off != want.off)) {
		applied1 = true;
		if (fpga_afe_apply(1, &want)) {
			LOG_WRN("scope_acq: CH2 front end not applied");
		}
	}
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		pos_sync(ch, &cfg, ch == 0 ? applied : applied1);
	}
	s_afe_applied = g;
}

bool scope_acq_cfg_applied(void)
{
	return scope_cfg_gen() == s_afe_applied;
}

/* ---- calibration capture path (awto-2000#246) ---- */

/* Forced trigger once the ring is full, decim 0: no AUTO floor, no trigger wait. post only has to be > 0. */
#define CAL_POST 16u
#define CAL_HW_WAIT_MS 250   /* acq thread's in-flight capture ends within WAIT_POLL_MS once stopped; + one ring read, x1.25 */

static bool s_cal_dual;   /* cal captures run in dual mode (each ADC half its own channel) */

int scope_acq_cal_begin(void)
{
	scope_acq_stop();
	if (k_mutex_lock(&s_hw, K_MSEC(CAL_HW_WAIT_MS)) != 0) {
		LOG_WRN("scope_acq: cal: capture hardware busy for %d ms", CAL_HW_WAIT_MS);
		return -EBUSY;
	}
	s_cal_dual = false;
	return fast_route(0);
}

void scope_acq_cal_mode(bool dual)
{
	s_cal_dual = dual && fpga_has_dual();
}

bool scope_acq_cal_dual(void)
{
	return s_cal_dual;
}

void scope_acq_cal_end(void)
{
	k_mutex_unlock(&s_hw);
}

int scope_acq_cal_capture(unsigned int ch, unsigned int n, float *mean_a, float *mean_b)
{
	static uint8_t buf[FPGA_CAPTURE_DEPTH * 4];
	struct fpga_trigger t = { .edge = FPGA_EDGE_RISING, .level = A2K_ZERO_CODE, .hyst = SCOPE_ACQ_HYST,
				  .post = CAL_POST, .force = true };
	const uint16_t depth = fpga_ring_depth();
	uint16_t wp;
	uint32_t sum[2] = { 0, 0 };
	bool clip = false;

	if (ch > 1) {
		return -EINVAL;
	}
	t.dual = s_cal_dual;
	n = MIN(n, (unsigned int)sizeof(buf)) & ~1u;
	if (n == 0) {
		return -EINVAL;
	}
	afe_sync();   /* scope_cfg changes reach the relays here, the acq thread is parked */
	int rc = fast_route(s_cal_dual ? -1 : (int)ch);
	const unsigned int par = ch == 0 ? AW2_DUAL_CH1_PAR : AW2_DUAL_CH1_PAR ^ 1u;

	if (s_cal_dual) {
		t.tsel_b = par == 1u;
	}
	rc = rc ?: fpga_capture(&t, &wp);
	const uint16_t first = (uint16_t)((wp + t.post + 2u + depth - n) % depth);   /* the ring's newest byte is at wp + post + 1 */

	rc = rc ?: fpga_ring_read(first, buf, n);
	if (rc) {
		return rc;
	}
	uint8_t lo = 255, hi = 0;

	for (unsigned int i = 0; i < n; i++) {   /* n and depth are even: buf[i] has the parity of first + i */
		sum[(first + i) & 1u] += buf[i];
		if (!s_cal_dual || ((first + i) & 1u) == par) {   /* dual: the other half carries the other channel */
			lo = MIN(lo, buf[i]);
			hi = MAX(hi, buf[i]);
		}
	}
	clip = lo == 0 || hi == 255;
	if (clip) {
		LOG_WRN("scope_acq: cal capture clipped, bytes %u..%u", lo, hi);
	}
	*mean_a = (float)sum[0] / ((float)n / 2.0f);   /* even ring bytes: slice A, the reference of the interleave balance */
	*mean_b = (float)sum[1] / ((float)n / 2.0f);
	if (s_cal_dual) {   /* the channel's own ADC half: both means are its bytes */
		*mean_a = *mean_b = (par ? *mean_b : *mean_a);
	}
	return clip ? -ERANGE : 0;
}

static void invert(uint8_t *s, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		s[i] = (uint8_t)MIN(256 - s[i], 255);
	}
}

static void acq_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	k_sem_init(&s_ring.ready, 0, 1);
	k_sem_init(&s_ring.done, 0, 1);

	while (true) {
		k_sem_take(&s_go, K_FOREVER);
		const struct acq_backend *be = atomic_get(&s_running) ? pick() : NULL;

		if (!be) {
			continue;
		}
		k_mutex_lock(&s_hw, K_FOREVER);
		if (!atomic_get(&s_running)) {   /* stopped while waiting for the cal path */
			k_mutex_unlock(&s_hw);
			continue;
		}
		s_be = be;
		struct fpga_trigger trig;
		struct scope_cfg cfg;
		atomic_val_t gen = atomic_get(&s_trig_gen);

		afe_sync();
		scope_cfg_get(&cfg);
		k_mutex_lock(&s_lock, K_FOREVER);
		trig = s_trig;
		s_work.tb = MIN(s_tb, A2K_TB_AW2_COUNT - 1);
		k_mutex_unlock(&s_lock);
		s_work.level = trig.level;
		s_work.edge = trig.edge;
		const struct acq_mode md = acq_mode_of(&cfg);

		s_work.sweep = atomic_get(&s_mean) ? SCOPE_SWEEP_AUTO : cfg.sweep;   /* the meter reads whatever is there */
		/* one channel on: the trigger follows it (stock); both off: no trigger source */
		s_work.src = md.dual ? cfg.trig_src : md.ch;
		s_work.src_off = !md.dual && !cfg.ch[md.ch].on;
		s_work.have = 0;
		s_work.vpos[0] = (int16_t)s_pos_applied[0];
		s_work.vpos[1] = (int16_t)s_pos_applied[1];
		s_work.force = atomic_get(&s_force) != 0;
		s_work.triggered = false;
		s_work.roll = s_work.tb >= A2K_TB_AW2_ROLL && !aw2_dig();
		s_work.trig_idx = SCOPE_ACQ_TRIG_INDEX;
		s_work.decim = 0;   /* aw2_capture sets the ring decimation */
		s_work.start = (uint32_t)atomic_inc(&s_started) + 1u;
		if (pos_settling()) {
			atomic_set(&s_pos_gate, (atomic_val_t)s_work.start);   /* its data may hold the DAC tail */
		}
		const int idle = s_work.roll ? SCOPE_ST_ROLL : s_work.sweep == SCOPE_SWEEP_AUTO ? SCOPE_ST_AUTO : SCOPE_ST_WAIT;

		atomic_set(&s_idle_state, idle);
		if (s_work.roll || atomic_get(&s_state) != SCOPE_ST_TRIGD) {   /* TRIG'D holds until a capture waits for its edge */
			atomic_set(&s_state, idle);
		}

		uint32_t awg_g = awg_gen();

		atomic_set(&s_arm_cfg, (atomic_val_t)s_afe_applied);
		atomic_set(&s_arm_awg, (atomic_val_t)awg_g);
		atomic_set(&s_arm_tb, s_work.tb);
		atomic_set(&s_arm_trig, gen);
		int rc = 0;
		int64_t c1 = k_uptime_get();

		rc = rc ?: be->capture(&s_work, gen);
		k_mutex_unlock(&s_hw);
		const uint32_t worst = be->worst_ms(s_work.tb);
		static int64_t s_wrn_at;
		static uint32_t s_wrn_skipped;

		if (k_uptime_get() - c1 > worst && (s_work.sweep == SCOPE_SWEEP_AUTO || s_work.force || s_work.roll)) {
			if (k_uptime_get() - s_wrn_at >= WRN_PERIOD_MS || !s_wrn_at) {
				LOG_WRN("scope_acq: capture %lld ms (worst %u ms) rc=%d, %u more since the last warning",
					k_uptime_get() - c1, worst, rc, s_wrn_skipped);
				s_wrn_at = k_uptime_get();
				s_wrn_skipped = 0;
			} else {
				s_wrn_skipped++;
			}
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

			if (cfg.ch[ch].invert) {
				invert(d, FPGA_CAPTURE_DEPTH);
			}
		}
		k_mutex_unlock(&s_lock);
		/* settled only once the frame is readable: a poller woken by this must not see the previous frame (#345) */
		s_cap_gen = s_afe_applied;
		s_cap_tb = s_work.tb;
		s_cap_awg = awg_g;
		s_cap_trig = gen;
		if (!s_work.roll) {
			atomic_set(&s_state, s_work.triggered ? SCOPE_ST_TRIGD : idle);
		} else {
			k_sem_give(&s_go);   /* roll: the next point is due whether or not a frame was consumed */
		}
		if (s_work.sweep == SCOPE_SWEEP_SINGLE && !s_work.roll) {
			scope_acq_stop();
			continue;
		}
	}
}

K_THREAD_DEFINE(scope_acq, ACQ_STACK_SIZE, acq_thread, NULL, NULL, NULL, ACQ_PRIORITY, 0, 0);

#include <zephyr/shell/shell.h>

static int cmd_acq_perf(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	int lo, hi;

	scope_acq_hpos_range(&lo, &hi);
	shell_print(sh, "frames %u: arm+wait %u us, read %u us, process %u us", s_perf.n, s_perf.arm_us, s_perf.read_us, s_perf.proc_us);
	shell_print(sh, "newest: seq %u trig_idx %u sweep %u triggered %d have %u valid_from %u",
		    s_latest.seq, s_latest.trig_idx, s_latest.sweep, s_latest.triggered, s_latest.have, s_latest.valid_from);
	shell_print(sh, "hpos applied %d range %d..%d", s_hpos_applied, lo, hi);
	return 0;
}

SHELL_CMD_REGISTER(acq_perf, NULL, "acq_perf: time split of the last capture", cmd_acq_perf);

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

int scope_acq_vpos_view(int vpos)
{
	return s_be && s_be->afe_pre ? 0 : vpos;   /* the offset DAC already moved the data */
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
	if (s_be == &acq_stock) {   /* stock row: max(active channels - 1, 0) */
		struct scope_cfg c;

		scope_cfg_get(&c);
		dual = c.ch[0].on && c.ch[1].on;
	}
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

/* After a change, the first capture that starts after the write is valid (flush). The offset DAC is written before
 * the relays (backend afe_pre), so its RC settles under the relay delays, awto-2000#303. */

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
	const uint8_t decim = fpga_decim_byte(t);
	int rc = fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));

	rc = rc ?: fpga_write(FPGA_REG_DECIM, &decim, 1);
	const uint8_t post[2] = { t->post, t->post >> 8 };

	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, post, fpga_ring_depth() > FPGA_CAPTURE_DEPTH ? 2 : 1);
	rc = rc ?: fpga_write_pre(t);
	return rc ?: fpga_write(FPGA_REG_CTRL, &go, 1);
}

/* Arm, then wait for the freeze. Returns 0 with *wp set, -EAGAIN if cancelled
 * (caller re-arms), or an SPI error. */
static int capture(const struct fpga_trigger *t, atomic_val_t gen, uint16_t *wp)
{
	uint8_t st = 0;
	const uint8_t off = 0, on = 1;
	const int64_t t_force = k_uptime_get() + t->auto_ms;
	bool forced = false;
	int rc = fpga_write(FPGA_REG_FORCE, &off, 1);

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
		if (rc == 0 && t->auto_ms && !forced && k_uptime_get() >= t_force) {
			rc = fpga_write(FPGA_REG_FORCE, &on, 1);   /* AUTO: fires once the ring has filled */
			forced = true;
		}
		k_sleep(K_MSEC(WAIT_POLL_MS));
	}
	if (forced) {
		(void)fpga_write(FPGA_REG_FORCE, &off, 1);
	}
	return rc;
}

/* Per-capture even/odd offset balance, shared with the stock backend. */
#define IL_FRAC_BITS 4
#define IL_MAX_DIFF  (16 << IL_FRAC_BITS)

void il_balance_apply(uint8_t *d, size_t n, uint16_t start, unsigned int corr, struct il_state *st, int32_t fallback_codes)
{
	int32_t sum[2] = { 0, 0 };
	size_t cnt[2] = { 0, 0 };
	bool clipped = false;

	for (size_t i = 0; i < n; i++) {
		const unsigned int par = (start + i) & 1;

		sum[par] += d[i];
		cnt[par]++;
		clipped |= d[i] == 0 || d[i] == 255;
	}
	if (!clipped && cnt[0] && cnt[1]) {
		const int64_t diff = ((int64_t)sum[corr ^ 1] * cnt[corr] - (int64_t)sum[corr] * cnt[corr ^ 1]) *
				     (1 << IL_FRAC_BITS) / ((int64_t)cnt[0] * cnt[1]);

		if (diff > -IL_MAX_DIFF && diff < IL_MAX_DIFF) {
			st->bal = (int32_t)diff;
			st->valid = true;
		}
	}
	const int32_t c = st->valid ? st->bal : fallback_codes * (1 << IL_FRAC_BITS);

	for (size_t i = 0; i < n; i++) {
		if (((start + i) & 1) == corr) {
			d[i] = (uint8_t)CLAMP(((int32_t)d[i] * (1 << IL_FRAC_BITS) + c + (1 << (IL_FRAC_BITS - 1))) >> IL_FRAC_BITS,
					      0, 255);
		}
	}
}

/* End of a streamed record: the balance of the parity sums, as il_balance_apply (corr = 1). */
static void il_acc_finish(const struct a2k_il_acc *a, struct il_state *st)
{
	if (!a->clipped && a->cnt[0] && a->cnt[1]) {
		const int64_t diff = ((int64_t)a->sum[0] * a->cnt[1] - (int64_t)a->sum[1] * a->cnt[0]) * (1 << IL_FRAC_BITS) /
				     ((int64_t)a->cnt[0] * a->cnt[1]);

		if (diff > -IL_MAX_DIFF && diff < IL_MAX_DIFF) {
			st->bal = (int32_t)diff;
			st->valid = true;
		}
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

/* Offset DAC (PWM + RC) settle after a position-only change, no relay delay to hide it under (awto-2000#312 gap 6). */
#define VPOS_SETTLE_MS 100
static bool aw2_offset(uint16_t mv_per_div);

/* Ring decimation and ring bytes per frame byte for timebase tb. Frame = 256 bytes around the trigger.
 * Fast steps (old decim < MINMAX_DECIM) and digital mode: one ring byte per frame byte. Else the deepest ring that
 * covers the screen at the lowest decim; k ring bytes per frame byte, (min, max) of 2k bytes per frame byte pair. */
struct aw2_plan {
	uint8_t decim;
	uint8_t k;
};

static struct aw2_plan aw2_plan_for(uint8_t tb, bool dig)
{
	const uint64_t ns = a2k_tb_ns[tb];
	const uint8_t d256 = (uint8_t)MAX(a2k_tb_decim(ns, FPGA_CAPTURE_DEPTH), 0);
	const uint16_t depth = fpga_ring_depth();

	if (dig || depth == FPGA_CAPTURE_DEPTH || d256 < SCOPE_ACQ_MINMAX_DECIM) {
		return (struct aw2_plan){ d256, 1 };
	}
	const uint8_t d = (uint8_t)MAX(a2k_tb_decim(ns, depth), 0);
	const uint64_t span = (uint64_t)A2K_HDIV * ns * 1000u / ((uint64_t)A2K_SAMPLE_PS << d);   /* ring bytes across the screen */

	return (struct aw2_plan){ d, (uint8_t)CLAMP((span + FPGA_CAPTURE_DEPTH - 1) / FPGA_CAPTURE_DEPTH, 1, depth / FPGA_CAPTURE_DEPTH) };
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
	int32_t half;      /* MINMAX: offset added to every byte, 1 / 16 codes; 0 = none */
	int32_t odd;       /* decim 0, k > 1: offset added to odd ring bytes, 1 / 16 codes; INT32_MIN = none */
	bool    acc_on;
};

static void aw2_chunk(uint8_t *t, size_t n, void *ctx)
{
	struct aw2_stream *s = ctx;

	if (s->acc_on) {
		a2k_il_acc_add(&s->acc, t, n, s->idx);
	}
	for (size_t i = 0; i < n; i++) {
		int32_t add = s->half;

		if (s->odd != INT32_MIN && ((s->idx + i) & 1)) {
			add = s->odd;
		}
		if (add) {
			t[i] = (uint8_t)CLAMP((((int32_t)t[i] << IL_FRAC_BITS) + add + (1 << (IL_FRAC_BITS - 1))) >> IL_FRAC_BITS, 0, 255);
		}
	}
	a2k_reduce_feed(&s->red, t, n);
	s->idx = (s->idx + n) % s->depth;
}

static void dig_feed(uint8_t *c, size_t n, void *ctx)
{
	a2k_dig_stream_feed(ctx, c, n);
}

static int aw2_capture_dig(struct scope_frame *f, uint16_t oldest, unsigned tw, unsigned lw, uint16_t depth, uint8_t decim, uint8_t *chunk)
{
	const uint8_t hi = (uint8_t)MIN(f->level + SCOPE_ACQ_HYST, 255), lo = (uint8_t)MAX(f->level - SCOPE_ACQ_HYST, 0);
	const uint32_t need = (uint32_t)SCOPE_ACQ_TRIG_INDEX << decim;   /* samples before the trigger the first column needs */
	unsigned first = tw;
	uint32_t acc = 0;
	int rc = 0;

	/* pass 1: backwards from the trigger word until the left edge of the screen is covered */
	while (rc == 0 && first > lw && acc < need) {
		const size_t end = 2u * first;
		size_t n = (size_t)(((oldest + end - 1) & (FPGA_MAX_BURST - 1)) + 1);   /* bytes back to the page start */

		n = MIN(n, end - 2u * lw);
		rc = fpga_ring_read((uint16_t)((oldest + end - n) % depth), chunk, n);
		for (size_t i = n; rc == 0 && i >= 2 && acc < need; i -= 2) {
			acc += a2k_dig_word_samples(&chunk[i - 2]);
			first--;
		}
	}
	struct a2k_dig_stream ds;

	a2k_dig_stream_init(&ds, f->s, sizeof(f->s), SCOPE_ACQ_TRIG_INDEX, decim, hi, lo, A2K_ZERO_CODE, decim >= 1, -(int32_t)acc);
	/* pass 2: forward from that word to the newest */
	rc = rc ?: fpga_ring_stream((uint16_t)((oldest + 2u * first) % depth), (size_t)depth - 2u * first, chunk, dig_feed, &ds);
	a2k_dig_stream_end(&ds);
	if (rc == 0 && decim >= 1) {
		minmax_order(f->s, sizeof(f->s));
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
	bool dig, gnd, inv;
	uint16_t gain;
	struct k_sem ready, done;
} s_ring;

static void ring_chunk(uint8_t *t, size_t n, void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_ring.abort) {
		return;
	}
	if (!s_ring.dig) {
		if (s_ring.gnd) {
			memset(t, A2K_ZERO_CODE, n);
		} else {
			a2k_cal_apply(s_ring.gain, t, n);
			if (s_ring.inv) {
				invert(t, n);
			}
		}
	}
	s_ring.buf = t;
	s_ring.n = n;
	k_sem_give(&s_ring.ready);
	if (k_sem_take(&s_ring.done, K_MSEC(RING_CHUNK_MS)) != 0) {
		s_ring.abort = true;
		LOG_WRN("scope_acq: ring consumer stalled");
	}
}

static void ring_serve(const struct scope_frame *f, uint16_t oldest, uint16_t depth, bool dig, uint8_t *chunk)
{
	struct scope_cfg cfg;

	scope_cfg_get(&cfg);
	s_ring.depth = depth;
	s_ring.dig = dig;
	s_ring.gnd = cfg.ch[0].coupling == SCOPE_CPL_GND;
	s_ring.inv = cfg.ch[0].invert;
	s_ring.gain = scope_acq_cal_gain(0, 0, f->mv_per_div);
	s_ring.end = s_ring.abort = false;
	(void)fpga_ring_stream(oldest, depth, chunk, ring_chunk, NULL);
	s_ring.end = true;
	k_sem_give(&s_ring.ready);
	atomic_set(&s_ring.req, 0);
}

static int aw2_capture(struct scope_frame *f, atomic_val_t gen)
{
	const uint16_t depth = fpga_ring_depth();
	const bool dig = aw2_dig();
	const struct aw2_plan pl = aw2_plan_for(f->tb, dig);
	struct fpga_trigger trig = {
		.edge = f->edge, .level = f->level, .hyst = SCOPE_ACQ_HYST,
		.post = depth / 2 - 2, .decim = pl.decim,
		.minmax = pl.decim >= SCOPE_ACQ_MINMAX_DECIM && fpga_has_minmax(),
	};
	static uint8_t chunk[FPGA_MAX_BURST];

	if (dig) {   /* run-length words: post counts ring bytes, 2 per word, even */
		trig.digital = true;
		trig.post = 2 * SCOPE_ACQ_DIG_POST_WORDS;
		trig.minmax = false;
		/* words before the trigger: DIG_PRE_WORDS of edges, plus the 16384-clock words a flat stretch of the left half screen
		 * is cut into (2 samples per clock) */
		const uint32_t flat = (((uint32_t)SCOPE_ACQ_TRIG_INDEX << pl.decim) + 32767u) / 32768u;

		trig.pre = fpga_has_pre() ? (uint16_t)MIN(2u * (SCOPE_ACQ_DIG_PRE_WORDS + flat), (unsigned)(depth - trig.post - 2)) : 0;
	} else if (fpga_has_pre()) {   /* the frame reads 128 frame bytes = 128 k ring bytes before the trigger */
		trig.pre = SCOPE_ACQ_TRIG_INDEX * pl.k;
	}
	/* AUTO: force after 2 records (fill + post), floor 100 ms so a 10 Hz edge still wins */
	trig.auto_ms = MAX(100, 2 * fpga_capture_window_ms(&trig));
	static struct il_state il[10];   /* per range: slice B (odd ring bytes) follows slice A; offset balance is MCU-only */
	struct fpga_afe afe;
	uint16_t wp;

	scope_acq_afe(0, &afe);
	struct il_state *st = &il[CLAMP(a2k_cal_step(afe.mv_per_div), 0, 9)];
	int rc = fpga_fast_set(FPGA_FAST_CH1, true);   /* both ADCs on CH1: aw2 pairs are one channel */

	if (aw2_offset(afe.mv_per_div)) {
		k_sleep(K_MSEC(VPOS_SETTLE_MS));
	}

	rc = rc ?: capture(&trig, gen, &wp);

	if (rc == 0) {
		const uint16_t oldest = (wp + trig.post + 2) % depth;

		if (atomic_get(&s_ring.req) && f->start > s_ring.after) {
			ring_serve(f, oldest, depth, dig, chunk);
		}

		if (dig) {   /* edge words -> one level per column, trigger word at the trigger column */
			const unsigned tw = (depth - trig.post - 2) / 2;   /* trigger word, counted from the oldest */

			rc = aw2_capture_dig(f, oldest, tw, trig.pre ? tw - trig.pre / 2 : 0, depth, pl.decim, chunk);
		} else {
			/* frame byte 0 sits (depth / 2 - 128 k) ring bytes after the oldest, the trigger at frame byte 128 */
			const uint16_t first = (uint16_t)((oldest + depth / 2 - (FPGA_CAPTURE_DEPTH / 2) * pl.k) % depth);
			const bool il_on = fpga_il_enabled() && st->valid;
			struct aw2_stream as = { .depth = depth, .idx = first, .odd = INT32_MIN,
						 .acc_on = pl.decim == 0 && pl.k > 1 && fpga_il_enabled() };

			a2k_reduce_init(&as.red, f->s, sizeof(f->s), pl.k);
			if (trig.minmax && il_on) {   /* B's offset from the last decim 0 record of this range; an extreme can come from either slice: half */
				as.half = st->bal / 2;
			}
			if (as.acc_on && st->valid) {
				as.odd = st->bal;
			}
			rc = fpga_ring_stream(first, (size_t)FPGA_CAPTURE_DEPTH * pl.k, chunk, aw2_chunk, &as);
			a2k_reduce_end(&as.red, A2K_ZERO_CODE);
			if (rc == 0 && (trig.minmax || pl.k > 1)) {
				minmax_order(f->s, sizeof(f->s));
			}
			if (rc == 0 && as.acc_on) {
				il_acc_finish(&as.acc, st);
			} else if (rc == 0 && pl.decim == 0 && fpga_il_enabled()) {   /* decim > 0 SAMPLE repeats slice A, the reference: nothing to correct */
				il_balance_apply(f->s, sizeof(f->s), first, 1, st, 0);
			}
		}
	}
	f->decim = pl.decim;
	f->pairs = trig.minmax || pl.k > 1 || (dig && pl.decim >= 1);
	f->mv_per_div = afe.mv_per_div;
	f->mv_per_div2 = 0;
	f->gain = scope_acq_cal_gain(0, 0, afe.mv_per_div);
	a2k_cal_apply(f->gain, f->s, sizeof(f->s));
	f->ts = a2k_sample_s(pl.decim) * pl.k;
	f->ring_ts = a2k_sample_s(pl.decim);
	return rc;
}

static float aw2_sample_s(uint8_t tb)
{
	const struct aw2_plan pl = aw2_plan_for(tb, aw2_dig());

	return a2k_sample_s(pl.decim) * pl.k;
}

/* One ring page read x 1.25 (`fpga ring`, docs/hantek/fpga-spi-v2.md step 4). Digital reads up to 3 passes. */
#define AW2_PAGE_US 360u
#define AW2_DIG_WORST_MS 1000u

/* <= 2 records (fill + one signal period within a record), the ring read, plus one status poll. */
static uint32_t aw2_worst_ms(uint8_t tb)
{
	const bool dig = aw2_dig();
	const struct aw2_plan pl = aw2_plan_for(tb, dig);
	const uint32_t read_us = (fpga_ring_depth() / FPGA_MAX_BURST) * AW2_PAGE_US * (dig ? 3u : 1u);

	if (dig) {   /* the ring fills with edges, not samples: pre + post words need ~80 periods; 1 s = signals above ~100 Hz */
		return AW2_DIG_WORST_MS + read_us / 1000u;
	}

	return (uint32_t)ceilf(2.0f * fpga_ring_depth() * a2k_sample_s(pl.decim) * 1000.0f) + read_us / 1000u + 1u + WAIT_POLL_MS;
}

/* Position moves the trace in the offset PWM (CH1 only, stock single-channel cal), as the V07 backend (awto-2000#326).
 * Compares with the MCU copy of the word, so a reloaded gateware gets it again. True if it was written. */
static bool aw2_offset(uint16_t mv_per_div)
{
#if defined(CONFIG_AW2_STOCK_FPGA)
	struct scope_cfg cfg;
	uint8_t have[2];

	scope_cfg_get(&cfg);
	const uint16_t word = scope_acq_dac_code(0, 0, mv_per_div, cfg.ch[0].vpos);

	if (fpga_read(FPGA_REG_PWM1, have, sizeof(have)) == 0 && (have[0] | have[1] << 8) == word) {
		return false;
	}
	if (fpga_offset_set(0, word)) {
		LOG_WRN("scope_acq: CH1 offset not written");
	}
	return true;
#else
	ARG_UNUSED(mv_per_div);
	return false;
#endif
}

static void aw2_afe_pre(unsigned int ch, const struct fpga_afe *want)
{
	if (ch == 0) {
		(void)aw2_offset(want->mv_per_div);
	}
}

static const struct acq_backend acq_aw2 = {
	.capture = aw2_capture, .sample_s = aw2_sample_s, .worst_ms = aw2_worst_ms,
	.afe_ms = FPGA_AFE_PULSE_MS + FPGA_AFE_SETTLE_MS, .afe_pre = aw2_afe_pre,
};
int scope_acq_ring(scope_ring_fn fn, void *ctx)
{
	if (!s_be || s_be != &acq_aw2 || fpga_ring_depth() <= FPGA_CAPTURE_DEPTH) {
		return -ENOTSUP;
	}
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

static int s_vpos_applied[SCOPE_CHANNELS] = { INT16_MAX, INT16_MAX };

/* Push the scope_cfg front end to the relays when the configuration changed; CH2 only on V07. */
static void afe_sync(const struct acq_backend *be, bool dual)
{
	uint32_t g = scope_cfg_gen();
	struct scope_cfg cfg;
	bool dac_moved = false;

	if (g == s_afe_applied) {
		return;
	}
	scope_cfg_get(&cfg);
	for (unsigned int ch = 0; ch < (dual ? 2u : 1u); ch++) {
		struct fpga_afe want, have;

		scope_cfg_afe(ch, &want);
		if (fpga_afe_get(ch, &have) || have.mv_per_div != want.mv_per_div || have.dc != want.dc ||
		    have.bw_limit != want.bw_limit || have.gnd != want.gnd || have.off != want.off) {
			if (be->afe_pre) {
				be->afe_pre(ch, &want);
			}
			if (fpga_afe_apply(ch, &want)) {
				LOG_WRN("scope_acq: CH%u front end not applied", ch + 1);
			}
		} else if (be->afe_pre && s_vpos_applied[ch] != cfg.ch[ch].vpos) {
			be->afe_pre(ch, &want);
			dac_moved = true;
		}
		s_vpos_applied[ch] = cfg.ch[ch].vpos;
	}
	if (dac_moved) {
		k_sleep(K_MSEC(VPOS_SETTLE_MS));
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
		s_be = be;
		struct fpga_trigger trig;
		struct scope_cfg cfg;
		atomic_val_t gen = atomic_get(&s_trig_gen);

		afe_sync(be, be == &acq_stock);
		scope_cfg_get(&cfg);
		k_mutex_lock(&s_lock, K_FOREVER);
		trig = s_trig;
		s_work.tb = be == &acq_stock ? s_tb : MIN(s_tb, A2K_TB_AW2_COUNT - 1);
		k_mutex_unlock(&s_lock);
		s_work.level = trig.level;
		s_work.edge = trig.edge;
		s_work.sweep = be == &acq_stock ? cfg.sweep : SCOPE_SWEEP_AUTO;
		s_work.src = cfg.trig_src;
		s_work.src_off = !cfg.ch[cfg.trig_src ? 1 : 0].on;
		s_work.vpos[0] = cfg.ch[0].vpos;
		s_work.vpos[1] = cfg.ch[1].vpos;
		s_work.force = atomic_get(&s_force) != 0;
		s_work.triggered = s_work.sweep != SCOPE_SWEEP_AUTO;   /* the stock backend reads STATUS b0 */
		s_work.roll = be == &acq_stock && s_work.tb >= A2K_TB_ROLL_FIRST;
		s_work.trig_idx = trig_index(be, s_work.tb, cfg.hpos);
		s_work.decim = (uint8_t)MAX(a2k_tb_decim(a2k_tb_ns[s_work.tb], FPGA_CAPTURE_DEPTH), 0);
		s_work.start = (uint32_t)atomic_inc(&s_started) + 1u;
		atomic_set(&s_state, s_work.roll ? SCOPE_ST_ROLL :
			   s_work.sweep == SCOPE_SWEEP_AUTO ? SCOPE_ST_AUTO : SCOPE_ST_WAIT);

		/* first record after a change starts with samples taken under the old settings: discard */
		bool discard = be->stale_start && !s_work.roll && afe_pending();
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
		if (!s_work.roll && s_work.triggered) {
			atomic_set(&s_state, SCOPE_ST_TRIGD);
		}
		if (s_work.sweep == SCOPE_SWEEP_SINGLE && !s_work.roll) {
			scope_acq_stop();
			continue;
		}
	}
}

K_THREAD_DEFINE(scope_acq, ACQ_STACK_SIZE, acq_thread, NULL, NULL, NULL, ACQ_PRIORITY, 0, 0);

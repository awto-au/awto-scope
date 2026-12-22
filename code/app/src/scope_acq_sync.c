#include "cal_run.h"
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
#include "a2k/dsp/acq_limit.h"
#include "a2k_board/awg.h"

LOG_MODULE_DECLARE(scope_acq, LOG_LEVEL_INF);

static uint32_t s_afe_applied = UINT32_MAX;   /* scope_cfg_gen() last pushed to the relays */
static uint32_t s_cap_gen = UINT32_MAX;       /* s_afe_applied / timebase / AWG gen of the last settled frame */
static uint8_t s_cap_tb = UINT8_MAX;
static uint32_t s_cap_awg = UINT32_MAX;
static atomic_val_t s_cap_trig = -1;           /* acq_trig_gen of the last settled frame */
/* settings the capture in flight was armed with */
static atomic_t s_arm_trig = ATOMIC_INIT(-1);
static atomic_t s_arm_cfg = ATOMIC_INIT(-1);
static atomic_t s_arm_awg = ATOMIC_INIT(-1);
static atomic_t s_arm_tb = ATOMIC_INIT(-1);

static atomic_t s_pos_gate;   /* newest capture that began inside an offset settle window */

/* Offset DAC settle (FPGA_OFFSET_SETTLE_MS, awto-2000#319): the display never waits; SCPI measurement / waveform queries and *OPC?
 * wait until the position is applied and settled, then take a frame captured after that. */
static int32_t s_pos_seen[SCOPE_CHANNELS] = { INT32_MIN, INT32_MIN };   /* vpos each channel's word was last synced for */
static uint32_t s_pos_write_ms;                                          /* k_uptime_get_32() of the last offset word write */
static bool s_pos_written;

static int s_pos_applied[SCOPE_CHANNELS];

static bool pos_settling(void);

/* The offset DAC position in effect, in codes. */
int scope_acq_vpos_dac(unsigned int ch)
{
	return ch < SCOPE_CHANNELS ? s_pos_applied[ch] : 0;
}

/* A capture about to begin: if the DAC is still settling its data may hold the tail. */
void acq_pos_mark(uint32_t start)
{
	if (pos_settling()) {
		atomic_set(&s_pos_gate, (atomic_val_t)start);
	}
}

/* Settings the capture in flight is armed with, and (once its frame is readable) the settings of the settled frame. */
void acq_settle_armed(atomic_val_t gen, uint32_t awg_g, uint8_t tb)
{
	atomic_set(&s_arm_cfg, (atomic_val_t)s_afe_applied);
	atomic_set(&s_arm_awg, (atomic_val_t)awg_g);
	atomic_set(&s_arm_tb, tb);
	atomic_set(&s_arm_trig, gen);
}

void acq_settle_done(atomic_val_t gen, uint32_t awg_g, uint8_t tb)
{
	s_cap_gen = s_afe_applied;
	s_cap_tb = tb;
	s_cap_awg = awg_g;
	s_cap_trig = gen;
}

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

/* Blocks until the pending position is applied and its settle time has passed. False on the acq_fresh_limit_ms bound. */
bool acq_pos_wait(const struct acq_backend *be)
{
	const int64_t t0 = k_uptime_get();
	const int64_t limit_ms = acq_fresh_limit_ms(be);

	while (pos_pending() || pos_settling()) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: position settle wait %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			return false;
		}
		k_sem_give(&acq_go);   /* the capture thread applies the change on its next capture */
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
	const struct acq_backend *be = acq_be;
	uint32_t seen = 0;
	bool any = scope_acq_latest(out, &seen);

	if (!be || !scope_acq_running() || !(pos_pending() || pos_settling() || (any && !pos_clean(out)))) {
		return any;
	}
	const int64_t t0 = k_uptime_get();
	const int64_t limit_ms = acq_fresh_limit_ms(be);

	(void)acq_pos_wait(be);
	seen = 0;
	any = scope_acq_latest(out, &seen);
	while (scope_acq_running() && !(any && pos_clean(out))) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: no frame after the position settle in %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			break;
		}
		k_sem_give(&acq_go);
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
void acq_afe_sync(void)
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

/* Front end or timebase changed since the last settled frame. */
static bool afe_pending(void)
{
	return scope_cfg_gen() != s_cap_gen || scope_acq_get_timebase() != s_cap_tb;
}

/* Any change not yet captured and settled: front end, timebase or AWG output. */
static bool change_pending(void)
{
	return afe_pending() || awg_gen() != s_cap_awg || atomic_get(&acq_trig_gen) != s_cap_trig;
}

/* Normal/Single armed with the current settings and waiting for an edge: settled, nothing more is coming. */
static bool armed_waiting(void)
{
	return atomic_get(&acq_state) == SCOPE_ST_WAIT && atomic_get(&s_arm_trig) == atomic_get(&acq_trig_gen) &&
	       (uint32_t)atomic_get(&s_arm_cfg) == scope_cfg_gen() && (uint32_t)atomic_get(&s_arm_awg) == awg_gen() &&
	       atomic_get(&s_arm_tb) == scope_acq_get_timebase();
}


/* Fresh-frame bound: 2 x (worst_ms + pending relay switching) x 1.25 (a2k_acq_limit_ms), plus for a pending change
 * 1.25 x (worst_ms for the discarded capture + one capture straddling the change). */
int64_t acq_fresh_limit_ms(const struct acq_backend *be)
{
	uint8_t tb = scope_acq_get_timebase();
	uint32_t worst = be->worst_ms(tb);
	uint32_t afe_ms = scope_cfg_gen() != s_afe_applied ? SCOPE_CHANNELS * be->afe_ms : 0;

	return a2k_acq_limit_ms(worst + afe_ms) +
	       (change_pending() ? (2 * worst * 5 + 3) / 4 : 0);
}

/* Wait for a capture begun after the call: the in-flight one finishes, then a new one
 * (acq_fresh_limit_ms). False if none came: a stale frame is never returned as fresh.
 * Normal sweep waiting for a trigger: the forced frame counts, no other capture is coming. */
static bool fresh_raw(struct scope_frame *out)
{
	uint32_t seen = 0;
	uint32_t after = (uint32_t)atomic_get(&acq_started);
	int64_t t0 = k_uptime_get();
	bool any = scope_acq_latest(out, &seen);

	/* The acq thread picks the backend (SPI, too deep for the caller's stack):
	 * allow it two display refreshes at the lowest priority to start its first capture. */
	for (int i = 0; !acq_be && scope_acq_running() && i < 2 * SCOPE_ACQ_POLL_MS; i++) {
		k_sem_give(&acq_go);
		k_sleep(K_MSEC(1));
	}
	const struct acq_backend *be = acq_be;

	if (!be) {
		LOG_WRN("scope_acq: no capture backend (no aw2_gateware)");
		return any;
	}
	int64_t limit_ms = acq_fresh_limit_ms(be);

	while (scope_acq_running() && !(any && (out->start > after || (out->force && !change_pending() &&
								       atomic_get(&acq_state) == SCOPE_ST_WAIT)))) {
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
	for (int i = 0; i < 2 && ok && acq_be && (pos_pending() || pos_settling() || !pos_clean(out)); i++) {
		(void)acq_pos_wait(acq_be);
		ok = fresh_raw(out);
	}
	return ok;
}

bool scope_acq_next(struct scope_frame *out, uint32_t *seen)
{
	const struct acq_backend *be = acq_be;
	int64_t t0 = k_uptime_get();

	if (!be) {
		return false;
	}
	const int64_t limit_ms = acq_fresh_limit_ms(be);

	while (scope_acq_running()) {
		if (scope_acq_latest(out, seen) && pos_clean(out)) {   /* hands the capture thread its next go */
			return true;
		}
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: no next frame in %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			return false;
		}
		k_sem_give(&acq_go);
		k_sleep(K_MSEC(1));
	}
	return false;
}

bool scope_acq_settling(void)
{
	bool busy = acq_be && scope_acq_running() && ((change_pending() && !armed_waiting()) || pos_pending() || pos_settling());

	if (busy) {
		k_sem_give(&acq_go);   /* captures run on demand: a poller must keep the settle going */
	}
	return busy;
}

int scope_acq_settle_wait(void)
{
	const struct acq_backend *be = acq_be;
	int64_t t0 = k_uptime_get();

	if (!be) {
		return 0;
	}
	const int64_t limit_ms = acq_fresh_limit_ms(be);

	while (scope_acq_running() && change_pending() && !armed_waiting()) {
		if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scope_acq: settle wait for *OPC? %lld ms (limit %lld ms)", k_uptime_get() - t0, limit_ms);
			return -ETIMEDOUT;
		}
		k_sem_give(&acq_go);   /* nobody consuming frames: let the change be captured */
		k_sleep(K_MSEC(WAIT_POLL_MS));
	}
	return acq_pos_wait(be) ? 0 : -ETIMEDOUT;
}

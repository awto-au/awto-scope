#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM)

#include <errno.h>
#include <zephyr/logging/log.h>
#include "a2k_board/buzzer.h"
#include "a2k_board/dmm.h"
#include "a2k_board/persist.h"
#include "dmm_priv.h"

#ifdef DMM_HAS_FRONT
LOG_MODULE_DECLARE(a2k_dmm);

static bool s_front_up;
static atomic_t s_req_func = ATOMIC_INIT(-1);
static atomic_t s_switching = ATOMIC_INIT(-1);   /* target while a switch (and guard) runs */
static enum dmm_func s_func = DMM_FN_DCV;
static uint32_t s_func_seq_done;   /* frame count when the last sequence finished */

void dmm_dc_volts(void)
{
	dmm_run_func(DMM_FN_DCV);
	s_func = DMM_FN_DCV;
}

/* fw_dmm_validate_mode_codes: does the frame's annunciator set match the function? */
static bool frame_matches(enum dmm_func f, const struct dmm_reading *r)
{
	bool ac = r->flags & DMM_FLAG_AC, dc = r->flags & DMM_FLAG_DC, m = r->prefix_exp10 == -3;

	switch (f) {
	case DMM_FN_DCV:   return r->unit == DMM_UNIT_VOLT && dc && !m;
	case DMM_FN_ACV:   return r->unit == DMM_UNIT_VOLT && ac;
	case DMM_FN_MV:    return r->unit == DMM_UNIT_VOLT && dc && m;
	case DMM_FN_OHM:   return r->unit == DMM_UNIT_OHM && !(r->flags & DMM_FLAG_BEEP);
	case DMM_FN_CONT:  return r->unit == DMM_UNIT_OHM && (r->flags & DMM_FLAG_BEEP);
	case DMM_FN_DIODE: return r->flags & DMM_FLAG_DIODE;
	case DMM_FN_CAP:   return r->unit == DMM_UNIT_FARAD;
	case DMM_FN_DCA:   return r->unit == DMM_UNIT_AMPERE && dc && !m;
	case DMM_FN_ACA:   return r->unit == DMM_UNIT_AMPERE && ac && !m;
	case DMM_FN_DCMA:  return r->unit == DMM_UNIT_AMPERE && dc && m;
	case DMM_FN_ACMA:  return r->unit == DMM_UNIT_AMPERE && ac && m;
	default:           return true;
	}
}


/* ── current-mode guard (awto-2000#256) ───────────────────────────────────────
 * Stock fw_dmm_mode_dispatch / fw_dmm_func_a / fw_dmm_func_ma switch with no voltage check.
 * Before A/mA: measure DC V then AC V, refuse when every frame is above DMM_GUARD_MV (overload counts). */
#define SETTLE_FRAMES 8     /* also the mode self-check below */
#define GUARD_FRAMES  2     /* consecutive frames per measurement; refuse only if all exceed */
/* AC V converter: first frames after a switch decay from ~9 V (from CAP), awto-2000#298 */
#define AC_SKIP_FRAMES 2
/* Worst case: SETTLE_FRAMES to switch + skip + GUARD_FRAMES, x1.25. On expiry: refuse (fail safe). */
#define GUARD_WAIT_MS ((SETTLE_FRAMES + AC_SKIP_FRAMES + GUARD_FRAMES) * FRAME_MS * 5 / 4)
#define REFUSE_BEEP_MS 150  /* three beeps, UI choice: clearly not a key click */
#define WARN_BEEP_MS   400

static uint32_t s_refusals;
static int32_t s_refused_mv;
static bool s_ol_warned;

/* |value| in millivolts of a volts reading, saturated; -1 = overload */
static int32_t reading_mv(const struct dmm_reading *r)
{
	if (r->status == DMM_OVERLOAD) {
		return -1;
	}
	int64_t v = r->count < 0 ? -(int64_t)r->count : r->count;
	int e = r->exp10 + 3;

	for (; e > 0; e--) {
		v *= 10;
	}
	for (; e < 0; e++) {
		v /= 10;
	}
	return v > INT32_MAX ? INT32_MAX : (int32_t)v;
}

/* Blocks the dmm_front queue for SETTLE_FLUSH_FRAMES new frames, expiry, or a superseding request. */
static void settle_flush(enum dmm_func f, int64_t t0)
{
	struct dmm_reading r;
	uint32_t seq, last = 0;
	unsigned int frames = 0;
	int64_t t1 = k_uptime_get();

	dmm_reading_get(&r, &last);   /* frames up to now predate the sequence's end */
	while (k_uptime_get() - t1 < SETTLE_MAX_MS) {
		if (atomic_get(&s_req_func) >= 0) {
			return;
		}
		int rc = dmm_reading_get(&r, &seq);

		if ((rc && rc != -EOVERFLOW) || seq == last) {
			k_msleep(FRAME_POLL_MS);
			continue;
		}
		last = seq;
		if (++frames == (f == DMM_FN_CAP ? 1 : SETTLE_FLUSH_FRAMES)) {
			LOG_INF("dmm: %s ready in %lld ms", dmm_func_name(f), k_uptime_get() - t0);
			return;
		}
	}
	LOG_WRN("dmm: %s: %u of %d frames after %lld ms (limit %d ms)", dmm_func_name(f), frames,
		SETTLE_FLUSH_FRAMES, k_uptime_get() - t1, SETTLE_MAX_MS);
}

/* Switch to volts function f and read it. Returns false on timeout (mv unchanged). */
static bool measure_mv(enum dmm_func f, int32_t *mv)
{
	struct dmm_reading r;
	uint32_t seq, first = 0;
	int32_t least = INT32_MAX;   /* smallest |mV|; overload = INT32_MAX */
	int skip = f == DMM_FN_ACV ? AC_SKIP_FRAMES : 0;
	int got = 0;

	if (s_func != f) {
		dmm_run_func(f);
		s_func = f;
	}
	dmm_reading_get(&r, &first);
	for (int64_t t0 = k_uptime_get(); k_uptime_get() - t0 < GUARD_WAIT_MS; k_msleep(FRAME_POLL_MS)) {
		if (dmm_reading_get(&r, &seq) || seq == first || r.status == DMM_INVALID ||
		    !frame_matches(f, &r)) {
			continue;
		}
		first = seq;
		if (skip > 0) {
			skip--;
			continue;
		}
		int32_t m = reading_mv(&r);

		least = MIN(least, m < 0 ? INT32_MAX : m);
		if (++got == GUARD_FRAMES) {
			*mv = least == INT32_MAX ? -1 : least;
			return true;
		}
	}
	LOG_ERR("dmm: guard: no %s frames within %d ms", dmm_func_name(f), GUARD_WAIT_MS);
	return false;
}

/* true = at most DMM_GUARD_MV on the terminals */
static bool guard_pass(void)
{
	static const enum dmm_func probe[] = { DMM_FN_DCV, DMM_FN_ACV };

	for (int i = 0; i < ARRAY_SIZE(probe); i++) {
		int32_t mv = -1;

		if (!measure_mv(probe[i], &mv) || mv < 0 || mv > DMM_GUARD_MV) {
			s_refused_mv = mv;
			s_refusals++;
			LOG_WRN("dmm: current mode refused: %s %d mV (limit %d)", dmm_func_name(probe[i]),
				mv, DMM_GUARD_MV);
			buzzer_beep(REFUSE_BEEP_MS, 3);
			return false;
		}
		LOG_INF("dmm: guard: %s %d mV", dmm_func_name(probe[i]), mv);
	}
	return true;
}

bool dmm_is_current_mode(void) { return dmm_func_is_current(s_func); }

/* Frame older than this = no reading. Volts and ohm modes: 1.25 x the slowest measured frame gap (#313).
 * Cap: an open input sends one frame, then none for a long time (#313): 1.25 x that. */
#define STALE_MS     (900 * 5 / 4)
#define STALE_CAP_MS (6000 * 5 / 4)

int64_t dmm_stale_limit_ms(void) { return s_func == DMM_FN_CAP ? STALE_CAP_MS : STALE_MS; }
bool dmm_frame_is_current_func(const struct dmm_reading *r) { return frame_matches(s_func, r); }

uint32_t dmm_guard_refusals(int32_t *mv)
{
	if (mv) {
		*mv = s_refused_mv;
	}
	return s_refusals;
}

static void front_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	if (!s_front_up) {
		int rc = dmm_front_init();

		if (rc) {
			LOG_ERR("dmm: front end bring-up failed (%d)", rc);
			return;
		}
		s_front_up = true;
		s_func_seq_done = dmm_frame_count();
		LOG_INF("dmm: front end up, DC volts (SR1 0x%02x SR2 0x%02x)", dmm_sr_get(0), dmm_sr_get(1));
	}
	atomic_val_t f = atomic_get(&s_req_func);

	if (f >= 0) {
		int64_t t0 = k_uptime_get();

		atomic_set(&s_switching, f);
		atomic_set(&s_req_func, -1);
		enum dmm_func prev = s_func;
		bool refused = dmm_func_is_current(f) && !dmm_func_is_current(prev) && !guard_pass();

		if (refused) {
			f = prev;   /* the probe left the meter in volts: back to where the user was */
		}
		if (!refused || s_func != (enum dmm_func)f) {
			dmm_run_func((enum dmm_func)f);
		}
		s_func = (enum dmm_func)f;
		s_func_seq_done = dmm_frame_count();
		settle_flush(s_func, t0);
		atomic_set(&s_switching, -1);
		LOG_INF("dmm: %s (SR1 0x%02x SR2 0x%02x)", dmm_func_name(s_func), dmm_sr_get(0), dmm_sr_get(1));
	}
}
static K_WORK_DEFINE(s_front_work, front_work_fn);

/* Own queue: the sequences sleep for seconds and sysworkq also runs the USB CDC ACM work (SCPI).
 * Low priority: the ~1 s sequences must not starve the UI or capture threads. */
#define FRONT_STACK 928   /* 1.25 x the tour peak, bench/results/stack_tour/20261223-005607.json (awto-2000#400) */
#define FRONT_PRIO  10     /* with the other background threads */
static K_THREAD_STACK_DEFINE(s_front_stack, FRONT_STACK);
static struct k_work_q s_front_q;

/* Mode self-check: frames are ~4/s. Skip SETTLE_FRAMES after a sequence (the meter is still
 * switching), then re-send after MISMATCH_FRAMES wrong frames in a row; give up after RETRIES. */
#define CHECK_MS        500
#define MISMATCH_FRAMES 3
#define RETRIES         3

static void check_work_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(s_check_work, check_work_fn);

static void check_work_fn(struct k_work *w)
{
	static uint32_t last_seq, bad;
	static uint8_t retries;
	struct dmm_reading r;
	uint32_t seq;

	ARG_UNUSED(w);
	k_work_schedule(&s_check_work, K_MSEC(CHECK_MS));
	if (!s_front_up || atomic_get(&s_req_func) >= 0 || dmm_reading_get(&r, &seq) == -EAGAIN ||
	    seq == last_seq || seq < s_func_seq_done + SETTLE_FRAMES) {
		return;
	}
	last_seq = seq;
	if (dmm_is_current_mode() && r.unit == DMM_UNIT_AMPERE) {
		if (r.status == DMM_OVERLOAD && !s_ol_warned) {
			LOG_WRN("dmm: overload in current mode");
			buzzer_beep(WARN_BEEP_MS, 2);
		}
		s_ol_warned = r.status == DMM_OVERLOAD;
	}
	if (r.status == DMM_INVALID || frame_matches(s_func, &r)) {
		bad = 0;
		retries = 0;
		return;
	}
	if (++bad < MISMATCH_FRAMES || retries >= RETRIES) {
		return;
	}
	bad = 0;
	if (++retries == RETRIES) {
		LOG_ERR("dmm: meter not in %s after %u re-sends", dmm_func_name(s_func), RETRIES);
	}
	LOG_WRN("dmm: frame does not match %s, re-sending", dmm_func_name(s_func));
	atomic_set(&s_req_func, s_func);
	k_work_submit_to_queue(&s_front_q, &s_front_work);
}

bool dmm_func_supported(enum dmm_func f) { return f < DMM_FN_COUNT && dmm_seq_supported(f); }

int dmm_func_set(enum dmm_func f)
{
	if (!dmm_func_supported(f)) {
		return -ENOTSUP;
	}
	atomic_set(&s_req_func, f);
	k_work_submit_to_queue(&s_front_q, &s_front_work);
#ifdef CONFIG_AW2_UFM
	persist_settings_touch();
#endif
	return 0;
}

/* Longest sequence: CONT = OHM_BASE + two SELECT pulses + a wait + the frame check, twice (select_ohm).
 * Worst switch: into A/mA = two guard probes (sequence + GUARD_WAIT_MS each) + the target sequence + settle. */
#define SEQ_MAX_MS      1000
#define OHM_SEQ_MAX_MS  (500 + OHM_ATTEMPTS * (2 * 200 + 100 + SETTLE_MAX_MS))
#define SWITCH_WORST_MS (2 * (SEQ_MAX_MS + GUARD_WAIT_MS) + OHM_SEQ_MAX_MS + SETTLE_MAX_MS)

bool dmm_settling(void)
{
	return atomic_get(&s_req_func) >= 0 || atomic_get(&s_switching) >= 0;
}

int dmm_switch_wait(void)
{
	const int64_t limit = SWITCH_WORST_MS * 5 / 4, t0 = k_uptime_get();

	while (atomic_get(&s_req_func) >= 0 || atomic_get(&s_switching) >= 0) {
		if (k_uptime_get() - t0 > limit) {
			LOG_WRN("dmm: switch still running after %lld ms (limit %lld)", k_uptime_get() - t0, limit);
			return -ETIMEDOUT;
		}
		k_msleep(FRAME_POLL_MS);
	}
	return 0;
}

enum dmm_func dmm_func_get(void)
{
	atomic_val_t f = atomic_get(&s_req_func);
	atomic_val_t sw = atomic_get(&s_switching);

	/* the guard's volts probes move s_func; report the target until the switch ends */
	return f >= 0 ? (enum dmm_func)f : sw >= 0 ? (enum dmm_func)sw : s_func;
}

void dmm_front_start(void)
{
	k_work_queue_start(&s_front_q, s_front_stack, K_THREAD_STACK_SIZEOF(s_front_stack), FRONT_PRIO, NULL);
	k_thread_name_set(k_work_queue_thread_get(&s_front_q), "dmm_front");
	k_work_submit_to_queue(&s_front_q, &s_front_work);
	k_work_schedule(&s_check_work, K_MSEC(CHECK_MS));   /* ~1 s of stock waits: off the boot path */
}

#endif /* DMM_HAS_FRONT */

#endif /* CONFIG_AW2_DMM */

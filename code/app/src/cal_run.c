/* Calibration procedure (awto-2000#246, docs/hantek/calibration-process.md section 5). */
#include "cal_run.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#if defined(CONFIG_AW2_UFM) && defined(CONFIG_AW2_AWG) && defined(CONFIG_AW2_DMM)

#include "a2k/dsp/cal.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#include "a2k_board/battery.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "meter.h"
#include "scope_acq.h"
#include "scope_cfg.h"

LOG_MODULE_REGISTER(a2k_cal, LOG_LEVEL_INF);

/* DMM frame period: FRAME_MS of dmm.c (~4 frames/s). */
#define DMM_FRAME_MS      250
#define DMM_POLL_MS       50     /* poll step, not a timeout */
/* Frame 1 after an input change may straddle it, frame 2 is whole (dmm.c SETTLE_FLUSH_FRAMES). */
#define DMM_FLUSH_FRAMES  2
/* Two successive readings agree within this many digits (meter noise at 0 V in the mV range is a few digits). */
#define DMM_AGREE_DIGITS  5
/* 2 flush + 8 to get two agreeing readings, x1.25. Expiry: the step fails. */
#define DMM_READ_MAX_MS   ((DMM_FLUSH_FRAMES + 8) * DMM_FRAME_MS * 5 / 4)
#define METER_FRAMES      16u    /* half the SCPI VDC default: 32 frames x 175 ms per capture is 5.6 s a point */
#define SEARCH_FRAMES     4u
#define SCOPE_TB          14     /* a2k_tb_ns index 14 = 200 us/div: short records, DC does not care */
/* Offset PWM step response: worst of 18 bench steps 1008 ms (log "pwm settle"), x1.25 = 1260, rounded up. Expiry: fail. */
#define PWM_SETTLE_MAX_MS 1500
#define PWM_AGREE_CODE_Q  8      /* two successive frame means within 1/2 code: frame noise near mid-scale exceeds 3/16 */
#define MV_CLASS_MAX_UV   350000   /* DMM mV range is 400 mV: below this use it (0.1 mV steps) */
#define LEVEL_MAX_MV      2400     /* AWG |offset| limit 2.5 V, keep clear of the clamp */

static struct k_thread s_thread;
static K_THREAD_STACK_DEFINE(s_stack, 3072);
static volatile enum cal_state s_state;
static volatile bool s_abort;
static char s_msg[64] = "";

static void msg(const char *fmt, ...) __printf_like(1, 2);

static void msg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(s_msg, sizeof(s_msg), fmt, ap);
	va_end(ap);
	LOG_INF("cal: %s", s_msg);
}

static int chk(void) { return s_abort ? -ECANCELED : 0; }

/* DMM reading in uV and the uV value of its last digit. */
static int to_uv(const struct dmm_reading *r, int64_t *uv, int64_t *lsb)
{
	int e = r->exp10 + 6;
	int64_t v = r->count, l = 1;

	for (; e > 0; e--) {
		v *= 10;
		l *= 10;
	}
	for (; e < 0; e++) {
		v /= 10;
	}
	*uv = v;
	*lsb = l;
	return 0;
}

/* Two successive settled frames agree. */
static int dmm_uv(int64_t *out)
{
	struct dmm_reading r;
	uint32_t seq, last = 0;
	unsigned int fresh = 0;
	int64_t prev = 0, v = 0, lsb;
	bool have = false;
	const int64_t t0 = k_uptime_get();

	(void)dmm_reading_get(&r, &last);
	while (k_uptime_get() - t0 < DMM_READ_MAX_MS) {
		if (chk()) {
			return -ECANCELED;
		}
		int rc = dmm_reading_get(&r, &seq);

		if ((rc && rc != -EOVERFLOW) || seq == last) {
			k_msleep(DMM_POLL_MS);
			continue;
		}
		last = seq;
		if (++fresh <= DMM_FLUSH_FRAMES) {
			continue;
		}
		if (rc || r.status != DMM_OK || r.unit != DMM_UNIT_VOLT) {
			have = false;   /* autorange step or OL: start the agreement again */
			continue;
		}
		to_uv(&r, &v, &lsb);
		if (have && llabs(v - prev) <= DMM_AGREE_DIGITS * lsb) {
			*out = (v + prev) / 2;
			return 0;
		}
		prev = v;
		have = true;
	}
	LOG_WRN("cal: dmm no settled reading in %lld ms (limit %d ms), last %lld uV prev %lld", k_uptime_get() - t0,
		DMM_READ_MAX_MS, v, prev);
	return -ETIMEDOUT;
}

static int dmm_select(enum dmm_func f)
{
	if (dmm_func_get() == f && !dmm_settling()) {
		return 0;
	}
	int rc = dmm_func_set(f);

	return rc ?: dmm_switch_wait();
}

/* Set the AWG to DC mv; read the DMM. */
static int awg_dc_dmm(int mv, bool mvrange, int64_t *uv)
{
	int rc = dmm_select(mvrange ? DMM_FN_MV : DMM_FN_DCV);

	rc = rc ?: awg_set_offset_mv(mv);
	return rc ?: dmm_uv(uv);
}

/* Weighted least squares y = a * x + b on up to FIT_MAX points (uV): a in Q15, b in uV. */
#define FIT_MAX 12
struct fit { int n; int64_t x[FIT_MAX], y[FIT_MAX], w[FIT_MAX]; };

static void fit_add(struct fit *f, int64_t x, int64_t y, int64_t w)
{
	f->x[f->n] = x;
	f->y[f->n] = y;
	f->w[f->n++] = w;
}

static int fit_solve(const struct fit *f, int64_t *a_q15, int64_t *b)
{
	int64_t sw = 0, sx = 0, sy = 0, num = 0, den = 0;

	for (int i = 0; i < f->n; i++) {
		sw += f->w[i];
		sx += f->w[i] * f->x[i];
		sy += f->w[i] * f->y[i];
	}
	if (sw == 0) {
		return -EINVAL;
	}
	const int64_t mx = sx / sw, my = sy / sw;

	for (int i = 0; i < f->n; i++) {   /* about the means: <= 11 points x 100 x (2.4e6)^2 stays in 64 bits */
		num += f->w[i] * (f->x[i] - mx) * (f->y[i] - my);
		den += f->w[i] * (f->x[i] - mx) * (f->x[i] - mx);
	}
	const int64_t d = den >> 15;

	if (d <= 0) {
		return -EINVAL;
	}
	*a_q15 = (num + d / 2) / d;
	*b = my - ((*a_q15 * mx) >> 15);
	return 0;
}

static void conditions(struct persist_cal_cond *c, uint32_t unix_s, uint32_t seq)
{
	struct battery_info bi;

	memset(c, 0, sizeof(*c));
	c->unix_s = unix_s;
	c->seq = seq;
	c->temp_c10 = INT16_MIN;
	if (battery_sample(&bi) == 0) {
		c->temp_c10 = bi.temp_c10;
		c->vbat_mv = (uint16_t)MIN(bi.bat_mv, UINT16_MAX);
	}
}

/* ---- stage 1: AWG vs DMM -------------------------------------------------------------------- */

static int stage_awg(struct persist_cal_awg *out)
{
	static const int dcv_mv[] = { -2400, -1500, -750, 750, 1500, 2400 };
	static const int mv_mv[] = { -300, -150, 0, 150, 300 };
	struct fit f = { 0 };
	int64_t uv, a, b;
	int rc = awg_set_peak_mv(0);

	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(mv_mv); i++) {   /* mV range first: one DMM switch per range */
		msg("awg: dmm mV %d", mv_mv[i]);
		rc = awg_dc_dmm(mv_mv[i], true, &uv) ?: chk();
		fit_add(&f, mv_mv[i] * 1000, uv, 100);   /* 0.1 mV digits: weight = (1 mV / 0.1 mV)^2 */
	}
	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(dcv_mv); i++) {
		msg("awg: dmm V %d", dcv_mv[i]);
		rc = awg_dc_dmm(dcv_mv[i], false, &uv) ?: chk();
		fit_add(&f, dcv_mv[i] * 1000, uv, 1);
	}
	if (rc || fit_solve(&f, &a, &b)) {
		return rc ?: -EINVAL;
	}
	if (a < 0x6000 || a > 0xFFFF) {   /* 0.75 .. 2.0 */
		LOG_ERR("cal: awg gain q15 %lld out of range", a);
		return -ERANGE;
	}
	out->ver = PERSIST_VER_AWG;
	out->valid = 1;
	out->gain_q15 = (uint16_t)a;
	out->offset_uv = (int32_t)b;
	LOG_INF("cal: awg gain q15 %u offset %d uV", out->gain_q15, out->offset_uv);
	return 0;
}

/* ---- stage 2: scope channel + range --------------------------------------------------------- */

/* Meter DC mean of ch in uV at the current range; 0, or -errno. */
static int scope_dc(unsigned int ch, unsigned int frames, int32_t *uv, uint16_t *mv)
{
	struct meter_reading r;
	int rc = meter_read(ch, frames, &r);

	*uv = r.dc_uv;
	*mv = r.mv;
	return rc ?: chk();
}

/* Write the offset word and wait until two successive single-frame means agree. */
static int set_word(unsigned int ch, uint16_t w, int32_t *dc, uint16_t *mv)
{
	int32_t a, b;
	const int64_t t0 = k_uptime_get();
	int rc = fpga_offset_set(ch, w);

	rc = rc ?: scope_dc(ch, 1, &a, mv);
	while (rc == 0) {
		rc = scope_dc(ch, 1, &b, mv);
		if (rc == 0 && llabs((int64_t)b - a) * 16 <= (int64_t)PWM_AGREE_CODE_Q * *mv * 40) {
			break;
		}
		a = b;
		if (rc == 0 && k_uptime_get() - t0 > PWM_SETTLE_MAX_MS) {
			LOG_WRN("cal: pwm word %04x not settled in %lld ms (limit %d ms)", w, k_uptime_get() - t0,
				PWM_SETTLE_MAX_MS);
			rc = -ETIMEDOUT;
		}
	}
	if (rc == 0) {
		LOG_INF("cal: pwm settle %lld ms", k_uptime_get() - t0);
		rc = scope_dc(ch, SEARCH_FRAMES, dc, mv);
	}
	return rc;
}

/* Offset word that puts target_uv (input-referred, the DMM's reading of the AWG zero) at the middle code. */
static int search_zero(unsigned int ch, int32_t target_uv, uint16_t *word)
{
	unsigned int lo = 0, hi = 0xFFFF;
	int64_t best_err = INT64_MAX;
	uint16_t best = 0x8000;

	for (int i = 0; i < 16; i++) {
		const uint16_t mid = (uint16_t)((lo + hi) / 2);
		int32_t dc;
		uint16_t mv;
		int rc = set_word(ch, mid, &dc, &mv);

		if (rc) {
			return rc;
		}
		const int64_t err = (int64_t)dc - target_uv;

		if (llabs(err) < best_err) {
			best_err = llabs(err);
			best = mid;
		}
		if (err > 0) {
			hi = mid;
		} else {
			lo = mid;
		}
	}
	*word = best;
	return 0;
}

static int stage_range(unsigned int ch, unsigned int step, struct persist_cal_scope *sc)
{
	const uint16_t mv = scope_vdiv_mv(step);
	const bool mvrange = (int64_t)mv * 4096 <= MV_CLASS_MAX_UV;   /* 0.8 full scale inside the mV range */
	int64_t lvl_uv = MIN((int64_t)mv * 4096, mvrange ? MV_CLASS_MAX_UV : LEVEL_MAX_MV * 1000);
	const int lvl_mv = (int)(lvl_uv / 1000);
	int64_t v[3];
	int32_t m[3];
	uint16_t w, got;
	struct fit f = { 0 };
	int64_t a, b;
	int rc;

	scope_ch_set_vdiv(ch, step);
	rc = scope_acq_settle_wait() ?: dmm_select(mvrange ? DMM_FN_MV : DMM_FN_DCV) ?: chk();
	/* zero: AWG at 0, DMM says what it really is */
	rc = rc ?: awg_dc_dmm(0, mvrange, &v[1]);
	rc = rc ?: search_zero(ch, (int32_t)v[1], &w);
	rc = rc ?: set_word(ch, w, &m[1], &got);
	if (rc) {
		return rc;
	}
	sc->dac[ch][step] = w;
	rc = scope_dc(ch, METER_FRAMES, &m[1], &got);
	for (int i = 0; rc == 0 && i < 2; i++) {
		const int idx = i ? 2 : 0;

		msg("CH%u step %u level %d mV", ch + 1, step, i ? lvl_mv : -lvl_mv);
		rc = awg_dc_dmm(i ? lvl_mv : -lvl_mv, mvrange, &v[idx]);
		rc = rc ?: scope_dc(ch, METER_FRAMES, &m[idx], &got);
	}
	if (rc) {
		return rc;
	}
	for (int i = 0; i < 3; i++) {
		fit_add(&f, v[i], m[i], 1);
	}
	if (fit_solve(&f, &a, &b) || a < 0x4000 || a > 0x10000) {   /* scope reads 0.5 .. 2.0 x the DMM */
		LOG_ERR("cal: CH%u %u mV fit failed a %lld", ch + 1, mv, a);
		return -ERANGE;
	}
	const int64_t g = ((int64_t)1 << 30) / a;   /* Q15 of 1 / a */

	if (g < 0x4000 || g > 0xFFFF) {
		return -ERANGE;
	}
	sc->gain_q15[ch][step] = (uint16_t)g;
	sc->offset[ch][step] = (int16_t)CLAMP(((b * g >> 15) * A2K_METER_ZERO_Q) / ((int64_t)mv * 40),
					      INT16_MIN, INT16_MAX);
	LOG_INF("cal: CH%u %u mV: word %04x gain q15 %u zero %d/16 code (%lld uV at 0 V)", ch + 1, mv, w,
		sc->gain_q15[ch][step], sc->offset[ch][step], b);
	return 0;
}

/* ---- run ------------------------------------------------------------------------------------ */

static void run(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2); ARG_UNUSED(p3);
	static struct persist_cal_scope sc;
	static struct persist_cal_awg aw;
	const uint32_t unix_s = (uint32_t)(uintptr_t)p1;
	struct persist_cal_scope old_sc = *persist_cal_scope();
	struct persist_cal_awg old_aw = *persist_cal_awg();
	struct scope_setup setup;
	const struct awg_cfg ac = *awg_cfg();
	const enum dmm_func dfn = dmm_func_get();
	const bool was_running = scope_acq_running();
	const uint32_t seq = old_sc.cond.seq + 1;
	int rc;

	scope_setup_get(&setup);
	memset(&sc, 0, sizeof(sc));
	memset(&aw, 0, sizeof(aw));
	persist_cal_scope()->valid = 0;   /* raw readings: no gain, zero trim or offset word */
	persist_cal_awg()->valid = 0;
	/* AWG: DC from a sine of zero amplitude */
	rc = awg_set_type(A2K_AWG_SINE) ?: awg_set_peak_mv(0) ?: awg_set_offset_mv(0) ?: awg_enable(true);
	conditions(&aw.cond, unix_s, seq);
	rc = rc ?: stage_awg(&aw);
	if (rc == 0) {
		scope_ch_set_on(0, true);
		scope_ch_set_coupling(0, SCOPE_CPL_DC);
		scope_acq_set_timebase(SCOPE_TB);
		scope_acq_start();
		rc = scope_acq_settle_wait();
	}
	sc.ver = PERSIST_VER_SCOPE;
	conditions(&sc.cond, unix_s, seq);
	for (int step = SCOPE_VDIV_STEPS - 1; rc == 0 && step >= 0; step--) {
		rc = stage_range(0, (unsigned int)step, &sc);
	}
	if (rc == 0) {
		sc.valid = 1;
		sc.ch_mask = 1;   /* CH2: the aw2 capture backend delivers CH1 only (awto-2000#338) */
	}
	if (rc == 0) {
		bool was = ufm_writes_armed();

		*persist_cal_scope() = sc;
		*persist_cal_awg() = aw;
		persist_cal_awg()->valid = 1;
		ufm_arm_writes(true);
		rc = persist_cal_save(UFM_ID_CAL_AWG) ?: persist_cal_save(UFM_ID_CAL_SCOPE);
		if (rc == -ENOSPC) {   /* log full: rewrite the live records into a fresh UFM */
			rc = persist_compact();
		}
		ufm_arm_writes(was);
	} else {
		*persist_cal_scope() = old_sc;
		*persist_cal_awg() = old_aw;
	}
	/* restore the instrument */
	awg_set_offset_mv(ac.off_mv);
	awg_set_peak_mv(ac.peak_mv);
	awg_set_type(ac.type);
	awg_set_freq(ac.freq_hz);
	awg_enable(ac.on);
	dmm_func_set(dfn);
	scope_setup_apply(&setup);   /* range, timebase, trigger as before; the afe re-applies the stored words */
	if (!was_running) {
		scope_acq_stop();
	}
	if (rc == -ECANCELED) {
		s_state = CAL_ABORTED;
		snprintf(s_msg, sizeof(s_msg), "aborted");
	} else if (rc) {
		s_state = CAL_FAILED;
		snprintf(s_msg, sizeof(s_msg), "failed %d", rc);
	} else {
		s_state = CAL_DONE;
		snprintf(s_msg, sizeof(s_msg), "done");
	}
	LOG_INF("cal: %s", s_msg);
}

int cal_run_start(uint32_t unix_s)
{
	if (s_state == CAL_RUNNING) {
		return -EBUSY;
	}
	s_abort = false;
	s_state = CAL_RUNNING;
	snprintf(s_msg, sizeof(s_msg), "starting");
	k_thread_create(&s_thread, s_stack, K_THREAD_STACK_SIZEOF(s_stack), run, (void *)(uintptr_t)unix_s, NULL, NULL,
			K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(&s_thread, "cal");
	return 0;
}

void cal_run_abort(void) { s_abort = true; }
enum cal_state cal_run_state(void) { return s_state; }
const char *cal_run_msg(void) { return s_msg; }
bool cal_run_active(void) { return s_state == CAL_RUNNING; }

#else

int cal_run_start(uint32_t unix_s) { ARG_UNUSED(unix_s); return -ENOTSUP; }
void cal_run_abort(void) {}
enum cal_state cal_run_state(void) { return CAL_IDLE; }
const char *cal_run_msg(void) { return "not built"; }
bool cal_run_active(void) { return false; }

#endif

#if defined(CONFIG_SHELL) && defined(CONFIG_AW2_UFM)
#include "a2k_board/persist.h"

static int cmd_run(const struct shell *sh, size_t argc, char **argv)
{
	int rc = cal_run_start(argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 0);

	shell_print(sh, "cal run: %d", rc);
	return rc;
}

static int cmd_abort(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	cal_run_abort();
	shell_print(sh, "cal abort requested");
	return 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const n[] = { "IDLE", "RUNNING", "DONE", "FAILED", "ABORTED" };
	const struct persist_cal_scope *s = persist_cal_scope();
	const struct persist_cal_awg *a = persist_cal_awg();

	ARG_UNUSED(argc); ARG_UNUSED(argv);
	shell_print(sh, "cal %s: %s", n[cal_run_state()], cal_run_msg());
	shell_print(sh, "awg: valid %u gain q15 %u offset %d uV  (seq %u, %d.%d C, %u mV, unix %u)", a->valid,
		    a->gain_q15, (int)a->offset_uv, (unsigned)a->cond.seq, a->cond.temp_c10 / 10, abs(a->cond.temp_c10) % 10,
		    a->cond.vbat_mv, (unsigned)a->cond.unix_s);
	shell_print(sh, "scope: valid %u ch_mask %u (seq %u, %d.%d C, %u mV, unix %u)", s->valid, s->ch_mask,
		    (unsigned)s->cond.seq, s->cond.temp_c10 / 10, abs(s->cond.temp_c10) % 10, s->cond.vbat_mv,
		    (unsigned)s->cond.unix_s);
	for (unsigned int ch = 0; ch < 2; ch++) {
		for (unsigned int i = 0; i < PERSIST_STEPS; i++) {
			shell_print(sh, "  CH%u step %u: word %04x gain %u zero %d", ch + 1, i, s->dac[ch][i], s->gain_q15[ch][i],
				    s->offset[ch][i]);
		}
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_cal,
	SHELL_CMD_ARG(run, NULL, "run [unix_time]: AWG vs DMM, then scope vs AWG per V/div; saves to the UFM", cmd_run, 1, 1),
	SHELL_CMD(abort, NULL, "stop a running calibration", cmd_abort),
	SHELL_CMD(status, NULL, "state and stored cal records", cmd_status),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(cal, &sub_cal, "calibration (awto-2000#246)", NULL);
#endif

/* Calibration (awto-2000#246, docs/hantek/calibration-process.md "Our calibration (aw2)").
 * Measure, then change once: no search, no settle-until-agree loops. Everything is linear. */
#include "cal_run.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#if defined(CONFIG_AW2_UFM) && defined(CONFIG_AW2_AWG) && defined(CONFIG_AW2_DMM)

#include "a2k/dsp/cal.h"
#include "a2k/dsp/meter.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#include "a2k_board/battery.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "a2k_board/power.h"
#include "scope_acq.h"
#include "scope_cfg.h"

LOG_MODULE_REGISTER(a2k_cal, LOG_LEVEL_INF);

/* ---- timing constants (what is waited for, where the value comes from, multiplier, expiry) ---- */

/* DMM frame period ~4 frames/s (dmm.c FRAME_MS). Frame 1 after an input change may straddle it, frame 2 is whole. */
#define DMM_FRAME_MS      250
#define DMM_POLL_MS       50      /* poll step, not a timeout */
#define DMM_SKIP_FRAMES   1       /* frames dropped after an AWG change; the next one is read */
/* Frame 1 skipped, frame 2 read, a few autorange / OL frames may follow: 5 frames x 1.25. Expiry: the step fails. */
#define DMM_READ_MAX_MS   (5 * DMM_FRAME_MS * 5 / 4)
#define PWM_SETTLE_MS     FPGA_OFFSET_SETTLE_MS
/* AWG DC step: the first 1 ms frame after awg_set_offset_mv() returns is already inside the 50 Hz hum (+-1 code). */
#define AWG_SETTLE_MS     2
/* Capture: forced, 250 MSa/s, newest 512 ring bytes (256 even) per frame ~0.9 ms. 20 frames 2 ms apart span two
 * 50 Hz mains periods (40 ms), so hum averages out. */
#define CAP_FRAMES        20
#define CAP_BYTES         512
#define CAP_GAP_MS        1
/* Wall-clock limits: measured stage times x 1.25 (#246 comment). Expiry: the run fails, the log names the stage. */
#define CAL_LIMIT_MS      17400   /* 1.25 x the two-channel cal stages incl. the signal probe (awto-2000#386) */
#define VER_LIMIT_MS      22900   /* 1.25 x the two-channel verify stages (awto-2000#338) */

/* ---- design constants ---- */

#define NSTEP             PERSIST_STEPS
#define GROUP_LO_LAST     4       /* steps 0..4 = 10..200 mV: no input attenuator; 5..9 = 500 mV..10 V: attenuator in */
#define ZERO_TOL_MCODE    1000    /* word accepted inside +-1 code: the trim stores the exact residual; run-to-run drift is ~0.3 code */
#define ZERO_AVG_CAPS     3       /* captures averaged at the final word for the trim (drift ~0.3 code at 10 V/div) */
#define ZERO_STEPS        4       /* nominal capture, one change, one confirm; more only if the slope was off (CH2 1 V/div moves 0.04 then 0.13 code/word) */
#define LEVEL_MAX_MV      2000    /* AWG output compresses beyond about -2.2 V (DMM: +40 mV deviation at a -2.4 V request, #246 comment) */
#define LEVEL_DIV_X2      6       /* test level +-3 div (75 codes) */
/* Per-sample noise is ~0.3 mV rms at every range, i.e. 32 codes at 10 mV/div and 16 at 20 mV/div (#246 comment): +-3 div clips
 * there. Those ranges use +-1 div / +-1.5 div and give no gain point (their group gain comes from the quieter ranges). */
#define NOISY_MV          50
#define GAIN_MIN_CODES    25      /* a range gives a gain point when +-level covers at least this many codes */
#define VER_POINTS        9
#define AWG_VER_POINTS    7

/* Offset words that centre 0 V on CH1 and DAC words per ADC code, per range: typical values of the stock calibration
 * (docs/hantek/calibration-process.md). Only the starting point and the slope: the zero is measured. */
static const uint16_t NOM_WORD[NSTEP] = { 0x823f, 0x843f, 0x8aff, 0x95ff, 0xac7f, 0x822f, 0x845f, 0x88bf, 0x963f, 0xac7f };

static struct k_thread s_thread;
static K_THREAD_STACK_DEFINE(s_stack, 4096);
static volatile enum cal_state s_state;
static volatile bool s_abort;
static char s_msg[64] = "";
static int64_t s_t0, s_limit_ms;

#define MAX_STAGES 8
static struct { const char *name; uint32_t ms; } s_stage[MAX_STAGES];
static unsigned int s_nstage;
static int64_t s_stage_t0;
static uint32_t s_total_ms, s_run_ms;
static const char *s_cur_stage = "";
static unsigned int s_stage_no, s_stage_n;
static bool s_verify_only;
static int s_skip_rc;   /* why the last cal run left CH2 uncalibrated: -ENODATA = no test signal; 0 = it was calibrated */

static void msg(const char *fmt, ...) __printf_like(1, 2);

static void msg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(s_msg, sizeof(s_msg), fmt, ap);
	va_end(ap);
}

static void stage_begin(const char *name)
{
	s_cur_stage = name;
	s_stage_no++;
	if (s_nstage < MAX_STAGES) {
		s_stage[s_nstage].name = name;
		s_stage[s_nstage].ms = 0;
	}
	s_stage_t0 = k_uptime_get();
}

static void stage_end(void)
{
	const uint32_t ms = (uint32_t)(k_uptime_get() - s_stage_t0);

	if (s_nstage < MAX_STAGES) {
		s_stage[s_nstage++].ms = ms;
		LOG_INF("cal: stage %s %u ms", s_stage[s_nstage - 1].name, ms);
	}
}

/* abort request or wall-clock limit */
static int chk(void)
{
	if (s_abort) {
		return -ECANCELED;
	}
	if (k_uptime_get() - s_t0 > s_limit_ms) {
		LOG_ERR("cal: %lld ms exceeds the limit %lld ms", k_uptime_get() - s_t0, s_limit_ms);
		return -ETIMEDOUT;
	}
	return 0;
}

#define MILLI(x) ((int)lroundf((x) * 1000.0f))

/* ---- DMM ---- */

static int dmm_select(enum dmm_func f)
{
	if (dmm_func_get() == f && !dmm_settling()) {
		return 0;
	}
	int rc = dmm_func_set(f);

	return rc ?: dmm_switch_wait();
}

/* Frame 2 after the call (frame 1 may straddle the input change), in uV; *lsb_uv = its last digit. */
static int dmm_uv(float *uv, float *lsb_uv)
{
	struct dmm_reading r;
	uint32_t seq, last = 0;
	unsigned int fresh = 0;
	const int64_t t0 = k_uptime_get();

	(void)dmm_reading_get(&r, &last);
	while (k_uptime_get() - t0 < DMM_READ_MAX_MS) {
		if (chk()) {
			return chk();
		}
		int rc = dmm_reading_get(&r, &seq);

		if ((rc && rc != -EOVERFLOW) || seq == last) {
			k_msleep(DMM_POLL_MS);
			continue;
		}
		last = seq;
		if (++fresh <= DMM_SKIP_FRAMES || rc || r.status != DMM_OK || r.unit != DMM_UNIT_VOLT) {
			continue;   /* straddling frame, autorange step or OL */
		}
		float v = (float)r.count, l = 1.0f;

		for (int e = r.exp10 + 6; e > 0; e--) {
			v *= 10.0f;
			l *= 10.0f;
		}
		for (int e = r.exp10 + 6; e < 0; e++) {
			v /= 10.0f;
		}
		*uv = v;
		*lsb_uv = l;
		return 0;
	}
	LOG_WRN("cal: no dmm reading in %lld ms (limit %d ms)", k_uptime_get() - t0, DMM_READ_MAX_MS);
	return -ETIMEDOUT;
}

/* The cal's one reference reading, uV. Today the built-in DMM; #334: a value the host supplies over SCPI
 * (:CALibrate:REFerence <V>) after the firmware sets the level and reports "waiting for reference". */
static int ref_uv(float *uv, float *lsb_uv) { return dmm_uv(uv, lsb_uv); }

/* ---- AWG ---- */

/* Volts the DAC code actually played makes, in uV: the 12-bit code is known exactly, so its quantisation is not an
 * error. Same maths as fpga_awg_volts / fpga_awg_table at amplitude 0; with a cal record out = gain * eq + offset. */
static float awg_true_uv(int mv, float *eq_uv_out)
{
	uint16_t amp, off;

	fpga_awg_volts(0, mv, &amp, &off);
	const int code = CLAMP((off + 8) >> 4, 0, 4095);
	const float eq = (32767.0f - 16.0f * (float)code) * 2500000.0f / 32767.0f;
	const struct persist_cal_awg *c = persist_cal_awg();

	*eq_uv_out = eq;
	return c->valid ? (float)c->gain_q15 / 32768.0f * eq + (float)c->offset_uv : eq;
}

/* AWG to DC mv; *true_uv = the output the played code makes, *eq_uv = the same on the nominal scale. */
static int s_blind = -1;      /* shell `cal blind <ch>`: that channel's stage plays 0 V while the model assumes mv (bench test of the no-signal check) */
static unsigned int s_cur_ch;   /* channel of the running scope stage */

static int awg_dc(int mv, float *true_uv, float *eq_uv)
{
	int rc = awg_set_offset_mv(s_blind >= 0 && (unsigned int)s_blind == s_cur_ch ? 0 : mv);

	k_msleep(AWG_SETTLE_MS);
	*true_uv = awg_true_uv(mv, eq_uv);
	return rc ?: chk();
}

/* y = a * x + b by weighted least squares. */
struct fit { int n; float x[16], y[16], w[16]; };

static void fit_add(struct fit *f, float x, float y, float w)
{
	f->x[f->n] = x;
	f->y[f->n] = y;
	f->w[f->n++] = w;
}

static int fit_solve(const struct fit *f, float *a, float *b)
{
	float sw = 0, sx = 0, sy = 0, num = 0, den = 0;

	for (int i = 0; i < f->n; i++) {
		sw += f->w[i];
		sx += f->w[i] * f->x[i];
		sy += f->w[i] * f->y[i];
	}
	if (sw <= 0) {
		return -EINVAL;
	}
	const float mx = sx / sw, my = sy / sw;

	for (int i = 0; i < f->n; i++) {
		num += f->w[i] * (f->x[i] - mx) * (f->y[i] - my);
		den += f->w[i] * (f->x[i] - mx) * (f->x[i] - mx);
	}
	if (den <= 0) {
		return -EINVAL;
	}
	*a = num / den;
	*b = my - *a * mx;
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
		c->vbat_mv = power_state()->valid ? (uint16_t)MIN(bi.bat_mv, UINT16_MAX) : 0;   /* 0 = no battery / unknown */
	}
}

/* ---- stage: AWG vs DMM ---- */

/* DMM DCV at -2.4 / 0 / +2.4 V fixes the gain; the mV range at 0 and +300 mV fixes the offset to 0.1 mV (the DCV digit
 * is 1 mV = 2.5 codes at 10 mV/div). x = volts of the played DAC code on the nominal scale, y = the DMM. */
static int stage_awg(struct persist_cal_awg *out)
{
	static const int dcv_mv[] = { -LEVEL_MAX_MV, 0, LEVEL_MAX_MV };
	static const int mv_mv[] = { 0, 300 };
	struct fit f = { 0 };
	float uv, lsb, eq, tr, a, b;
	int rc = 0;

	persist_cal_awg()->valid = 0;   /* nominal maths while measuring */
	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(dcv_mv); i++) {
		rc = dmm_select(DMM_FN_DCV) ?: awg_dc(dcv_mv[i], &tr, &eq) ?: ref_uv(&uv, &lsb);
		fit_add(&f, eq, uv, 1.0f);
		LOG_INF("cal: awg dcv %d mV: eq %d uV dmm %d uV", dcv_mv[i], (int)eq, (int)uv);
	}
	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(mv_mv); i++) {
		rc = dmm_select(DMM_FN_MV) ?: awg_dc(mv_mv[i], &tr, &eq) ?: ref_uv(&uv, &lsb);
		fit_add(&f, eq, uv, 100.0f);   /* 0.1 mV digits: weight = (1 mV / 0.1 mV)^2 */
		LOG_INF("cal: awg mV %d mV: eq %d uV dmm %d uV", mv_mv[i], (int)eq, (int)uv);
	}
	if (rc || fit_solve(&f, &a, &b)) {
		return rc ?: -EINVAL;
	}
	if (a < 0.75f || a > 2.0f) {
		LOG_ERR("cal: awg gain %d/1000 out of range", MILLI(a));
		return -ERANGE;
	}
	out->ver = PERSIST_VER_AWG;
	out->valid = 1;
	out->gain_q15 = (uint16_t)lroundf(a * 32768.0f);
	out->offset_uv = (int32_t)lroundf(b);
	LOG_INF("cal: awg gain q15 %u (%d/1000) offset %d uV", out->gain_q15, MILLI(a), out->offset_uv);
	return 0;
}

/* ---- scope capture ---- */

/* Mean raw code of the even ring bytes over CAP_FRAMES frames. -ERANGE: some byte clipped (mean still set). */
static float s_cap_se, s_cap_odd;   /* odd-byte (slice B) mean of the last cap(), logged: the interleave mismatch */   /* standard error of the last cap() mean: sd of the frame means / sqrt(frames) */

static int cap(unsigned int ch, float *mean)
{
	float sum = 0.0f, sq = 0.0f, sum_b = 0.0f;
	bool clip = false;

	for (int i = 0; i < CAP_FRAMES; i++) {
		float a, b;
		int rc = scope_acq_cal_capture(ch, CAP_BYTES, &a, &b);

		if (rc && rc != -ERANGE) {
			return rc;
		}
		clip |= rc == -ERANGE;
		sum += a;
		sum_b += b;
		sq += a * a;
		if (i < CAP_FRAMES - 1) {
			k_msleep(CAP_GAP_MS);
		}
	}
	s_cap_odd = sum_b / CAP_FRAMES;
	*mean = sum / CAP_FRAMES;
	s_cap_se = sqrtf(MAX(sq / CAP_FRAMES - *mean * *mean, 0.0f) / (CAP_FRAMES - 1));
	return chk() ?: (clip ? -ERANGE : 0);
}

static float uv_per_code(unsigned int step)
{
	return (float)scope_vdiv_mv(step) * 40.0f;   /* 25 codes per div */
}

static int level_mv(unsigned int step)
{
	const int mv = (int)scope_vdiv_mv(step);
	const int x2 = mv >= NOISY_MV ? LEVEL_DIV_X2 : mv >= 2 * 10 ? 3 : 2;

	return MIN(mv * x2 / 2, LEVEL_MAX_MV);
}

/* Zero word for one range: nominal word, measure, change by error / slope, confirm. Further captures only while the
 * confirm is still outside tolerance (the table slope was off): the slope is then taken from the last two points. */
static int zero_range(unsigned int ch, unsigned int step, float v0_uv, uint16_t *word, float *m_final, float *mo_final)
{
	const float want = (float)A2K_ZERO_CODE + v0_uv / uv_per_code(step);
	float cpw = 1.0f / a2k_cal_words_per_code((int)step), m = 0, mprev = 0, err = 0;
	uint16_t w = NOM_WORD[step], wprev = w;
	bool clip = false;

	for (int it = 0; it < ZERO_STEPS; it++) {
		int rc = fpga_offset_set(ch, w);

		k_msleep(PWM_SETTLE_MS);
		rc = rc ?: cap(ch, &m);
		clip = rc == -ERANGE;
		if (rc && !clip) {
			return rc;
		}
		err = m - want;
		LOG_INF("cal: CH%u %u mV: word %04x mean %d/1000 (odd bytes %d/1000) err %d/1000 code%s", ch + 1, scope_vdiv_mv(step),
			w, MILLI(m), MILLI(s_cap_odd), MILLI(err), clip ? " (clipped)" : "");
		if (fabsf(err) * 1000.0f <= ZERO_TOL_MCODE || it == ZERO_STEPS - 1) {
			break;
		}
		if (it > 0 && w != wprev) {
			const float ds = (m - mprev) / (float)((int)w - (int)wprev);

			if (ds > 0.25f * cpw && ds < 4.0f * cpw) {
				cpw = ds;
			}
		}
		mprev = m;
		wprev = w;
		w = (uint16_t)CLAMP((int)w - (int)lroundf(CLAMP(err / cpw, -8192.0f, 8192.0f)), 0, 0xFFFF);
	}
	if (fabsf(err) * 1000.0f > ZERO_TOL_MCODE) {
		LOG_ERR("cal: CH%u %u mV: zero not reached (err %d/1000 code)", ch + 1, scope_vdiv_mv(step), MILLI(err));
		return -ERANGE;
	}
	*word = w;
	float mo = s_cap_odd;

	for (int i = 1; i < ZERO_AVG_CAPS; i++) {   /* the trim carries the residual: average the drift */
		float x;
		int rc = cap(ch, &x);

		if (rc && rc != -ERANGE) {   /* noise at 10-20 mV/div touches 0 / 255 now and then; symmetric, so the mean holds */
			return rc;
		}
		m += x;
		mo += s_cap_odd;
	}
	*m_final = m / ZERO_AVG_CAPS;
	*mo_final = mo / ZERO_AVG_CAPS;
	return 0;
}

struct range_res {
	uint16_t word;
	float m0;        /* raw mean at the AWG's 0 with the final word */
	float m0b;       /* the same for ADC B (odd ring bytes) */
	float spanb;     /* ADC B's raw codes between +level and -level */
	float span;      /* raw codes between +level and -level; 0 = no gain point */
	float a;         /* raw gain: raw codes per nominal code */
};

/* Raw gain from two known levels. Leaves the AWG at -level. */
static int level_range(unsigned int ch, unsigned int step, struct range_res *r)
{
	const int lv = level_mv(step);
	float tp, tn, eq, mp, mn, mpb, mnb;
	int rc = awg_dc(lv, &tp, &eq) ?: cap(ch, &mp);

	mpb = s_cap_odd;
	rc = rc ?: awg_dc(-lv, &tn, &eq) ?: cap(ch, &mn);
	mnb = s_cap_odd;
	if (rc) {
		return rc;
	}
	r->span = mp - mn;
	r->spanb = mpb - mnb;
	r->a = r->span / ((tp - tn) / uv_per_code(step));
	LOG_INF("cal: CH%u %u mV: levels +-%d mV span %d/1000 code raw gain %d/1000", ch + 1, scope_vdiv_mv(step), lv,
		MILLI(r->span), MILLI(r->a));
	return 0;
}

/* Stored gain is q15 0x4000..0xFFFF: raw gain 0.5..2.0. Outside that the input carries no usable test signal. */
#define RAW_GAIN_MIN      0.5f
#define RAW_GAIN_MAX      2.0f
#define PROBE_STEP        5       /* 500 mV/div: +-1.5 V = +-75 codes, attenuator group HI, far from clipping */

/* The AWG's +-level must move the channel by roughly the nominal span; -ENODATA when it does not (nothing wired). */
static int signal_probe(unsigned int ch)
{
	struct range_res r = { 0 };
	uint16_t w;
	float m0, m0b;

	scope_ch_set_vdiv(ch, PROBE_STEP);
	int rc = zero_range(ch, PROBE_STEP, 0.0f, &w, &m0, &m0b);

	if (rc == -ERANGE) {
		rc = -ENODATA;   /* the zero cannot be reached: the input does not follow the AWG */
	}
	rc = rc ?: level_range(ch, PROBE_STEP, &r);
	if (rc == 0 && !(r.a >= RAW_GAIN_MIN && r.a <= RAW_GAIN_MAX)) {
		rc = -ENODATA;
	}
	if (rc == -ENODATA) {
		LOG_WRN("cal: CH%u no test signal (raw gain %d/1000): not calibrated", ch + 1, MILLI(r.a));
	}
	return rc;
}

static int stage_scope(unsigned int ch, struct persist_cal_scope *sc)
{
	struct range_res rr[NSTEP] = { 0 };
	float wsum[2] = { 0, 0 }, asum[2] = { 0, 0 }, bsum[2] = { 0, 0 }, v0, eq;
	int rc;

	s_cur_ch = ch;
	rc = awg_dc(0, &v0, &eq);
	rc = rc ?: signal_probe(ch);
	rc = rc ?: awg_dc(0, &v0, &eq);
	for (int step = NSTEP - 1; rc == 0 && step >= 0; step--) {
		const unsigned int s = (unsigned int)step;

		msg("CH%u %u mV", ch + 1, scope_vdiv_mv(s));
		scope_ch_set_vdiv(ch, s);
		rc = zero_range(ch, s, v0, &rr[s].word, &rr[s].m0, &rr[s].m0b);
		if (rc == 0 && scope_vdiv_mv(s) >= NOISY_MV && (float)level_mv(s) * 25.0f / (float)scope_vdiv_mv(s) >= (float)GAIN_MIN_CODES) {
			float tr;

			rc = level_range(ch, s, &rr[s]) ?: awg_dc(0, &tr, &eq);
			if (rc == 0) {
				const unsigned int g = s > GROUP_LO_LAST;

				wsum[g] += rr[s].span * rr[s].span;
				asum[g] += rr[s].span * rr[s].span * rr[s].a;
				bsum[g] += rr[s].span * rr[s].span * (rr[s].spanb > 0.0f ? rr[s].span / rr[s].spanb : 1.0f);
			}
		}
	}
	if (rc) {
		return rc;
	}
	/* gain per attenuator group (the amplifier steps are exact): span^2-weighted mean raw gain, g = 1 / raw gain */
	for (unsigned int s = 0; s < NSTEP; s++) {
		const unsigned int g = s > GROUP_LO_LAST;

		if (wsum[g] <= 0.0f) {
			return -EINVAL;
		}
		const float a = asum[g] / wsum[g];
		const float gain = 1.0f / a;

		if (!(a >= RAW_GAIN_MIN && a <= RAW_GAIN_MAX)) {
			LOG_ERR("cal: CH%u group gain out of the record range (raw %d/1000)", ch + 1, MILLI(a));
			return -ERANGE;
		}
		/* trim: the reading at the AWG's 0, g * (m0 - 128) codes, must equal v0 */
		const float res = gain * (rr[s].m0 - (float)A2K_ZERO_CODE) - v0 / uv_per_code(s);

		sc->dac[ch][s] = rr[s].word;
		sc->gain_q15[ch][s] = (uint16_t)CLAMP(lroundf(gain * 32768.0f), 0x4000, 0xFFFF);
		sc->offset[ch][s] = (int16_t)CLAMP(lroundf(res * A2K_METER_ZERO_Q), INT16_MIN, INT16_MAX);
		/* ADC B onto A (#340): gain = A span / B span, weighted like A's; add = what moves B's mean at 0 V onto A's */
		const float gb = bsum[g] / wsum[g];

		sc->b_gain_q15[ch][s] = (uint16_t)CLAMP(lroundf(gb * 32768.0f), 0x4000, 0xFFFF);
		sc->b_add[ch][s] = (int16_t)CLAMP(lroundf((rr[s].m0 - (float)A2K_ZERO_CODE - gb * (rr[s].m0b - (float)A2K_ZERO_CODE)) *
							A2K_METER_ZERO_Q), INT16_MIN, INT16_MAX);
		LOG_INF("cal: CH%u %u mV: adc B on A gain %d/1000 add %d/16 code (B 0 V mean %d/1000, A %d/1000)", ch + 1, scope_vdiv_mv(s), MILLI(gb),
			sc->b_add[ch][s], MILLI(rr[s].m0b), MILLI(rr[s].m0));
		LOG_INF("cal: CH%u %u mV: word %04x gain q15 %u (raw %d/1000) zero %d/16 code", ch + 1, scope_vdiv_mv(s),
			sc->dac[ch][s], sc->gain_q15[ch][s], MILLI(a), sc->offset[ch][s]);
	}
	sc->ch_mask |= BIT(ch);
	return 0;
}

/* ---- verify ---- */

/* Limits. Noise: the standard error of each 20-frame mean (s_cap_se) is measured per range; limits add 3 of it.
 * INL 1 code = 3 sigma + margin, plus the AWG's own deviation measured in the same run (one AWG step is 3 codes at
 * 10 mV/div); offset 0.5 code = 3 sigma; gain 1 % only where +-level covers GAIN_MIN_CODES. */
#define LIM_INL_MCODE     1000   /* + 3 x the standard error of the range's means + the AWG's deviation inside the span */
#define LIM_OFF_MCODE     500    /* + 3 x the standard error */
#define LIM_GAIN_PPM      10000  /* + 3 sigma of the slope from the standard error */
/* AWG vs DMM, +-2 V: the AWG's own curvature is +-10 mV (13-point DMM sweep, #246 comment); 20 mV = 1 % of the span + 2 DMM digits */
#define AWG_LSB_UV        700
#define LIM_AWG_UV        20000

struct vrow {
	uint16_t mv;
	int32_t gain_ppm;       /* fitted slope - 1 */
	int32_t off_mcode;      /* fitted reading at 0 V, milli-codes */
	int32_t inl_mcode;      /* max |reading - fit|, milli-codes */
	int32_t inl_ppm_span;   /* the same as ppm of the tested span */
	int32_t worst_mv;       /* AWG level of the worst point */
	int32_t span_mcode;     /* tested span, milli-codes */
	int32_t lim_inl_mcode, lim_off_mcode, lim_gain_ppm, se_mcode;
	int32_t ab_mcode;       /* max |ADC B trimmed - ADC A| over the points, milli-codes (#340) */
	bool gain_checked, pass;
};
static struct vrow s_v[2][NSTEP];
static struct { int32_t max_dev_uv, worst_mv, gain_ppm, lim_uv; bool pass, ran; int32_t pt_mv[AWG_VER_POINTS], dev_uv[AWG_VER_POINTS]; } s_va;
static bool s_vscope_ran[2], s_vscope_pass[2];
static char s_vmsg[96] = "NONE";
static enum { VER_NONE, VER_RUNNING, VER_PASS, VER_FAIL } s_vstate = VER_NONE;

/* Calibrated reading of a raw mean, uV: gain about 128 and the zero trim, as meter.c applies them. */
static float reading_uv(const struct persist_cal_scope *c, unsigned int ch, unsigned int step, float raw)
{
	const float g = (float)c->gain_q15[ch][step] / 32768.0f;
	const float codes = g * (raw - (float)A2K_ZERO_CODE) - (float)c->offset[ch][step] / A2K_METER_ZERO_Q;

	return codes * uv_per_code(step);
}

static int verify_awg(void)
{
	static const int pts[AWG_VER_POINTS] = { -2000, -1200, -600, 0, 600, 1200, 2000 };
	struct fit f = { 0 };
	float a, b, dev_max = 0, lsb_max = 0, tr, eq, lsb, uv[AWG_VER_POINTS], tru[AWG_VER_POINTS];
	int rc = dmm_select(DMM_FN_DCV), worst = 0;

	for (int i = 0; rc == 0 && i < AWG_VER_POINTS; i++) {
		rc = awg_dc(pts[i], &tr, &eq) ?: ref_uv(&uv[i], &lsb);
		tru[i] = tr;
		lsb_max = MAX(lsb_max, lsb);
		fit_add(&f, tr, uv[i], 1.0f);
	}
	if (rc || fit_solve(&f, &a, &b)) {
		return rc ?: -EINVAL;
	}
	for (int i = 0; i < AWG_VER_POINTS; i++) {
		const float d = fabsf(uv[i] - tru[i]);

		s_va.pt_mv[i] = pts[i];
		s_va.dev_uv[i] = (int32_t)(uv[i] - tru[i]);
		LOG_INF("cal: verify awg %d mV: true %d dmm %d dev %d uV", pts[i], (int)tru[i], (int)uv[i], (int)(uv[i] - tru[i]));
		if (d > dev_max) {
			dev_max = d;
			worst = pts[i];
		}
	}
	s_va.max_dev_uv = (int32_t)dev_max;
	s_va.worst_mv = worst;
	s_va.gain_ppm = (int32_t)lroundf((a - 1.0f) * 1e6f);
	s_va.lim_uv = LIM_AWG_UV + (int32_t)(2.0f * lsb_max);
	s_va.pass = s_va.max_dev_uv <= s_va.lim_uv;
	s_va.ran = true;
	LOG_INF("cal: verify awg: max dev %d uV @ %d mV (limit %d), slope vs model %d ppm: %s", s_va.max_dev_uv, worst,
		s_va.lim_uv, s_va.gain_ppm, s_va.pass ? "PASS" : "FAIL");
	return 0;
}

/* AWG at VER_POINTS levels across +-level_mv() (clipped to the AWG range): calibrated reading vs the true output. */
static int verify_range(unsigned int ch, unsigned int step)
{
	const struct persist_cal_scope *c = persist_cal_scope();
	const int lv = level_mv(step);
	const float upc = uv_per_code(step);
	struct fit f = { 0 };
	float tru[VER_POINTS], rd[VER_POINTS], m, tr, eq, a, b, inl = 0, se_max = 0, ab_max = 0;
	struct vrow *v = &s_v[ch][step];
	int worst = 0;

	scope_ch_set_vdiv(ch, step);
	int rc = fpga_offset_set(ch, c->dac[ch][step]);

	k_msleep(PWM_SETTLE_MS);
	for (int i = 0; rc == 0 && i < VER_POINTS; i++) {
		rc = awg_dc(lv * (i - VER_POINTS / 2) / (VER_POINTS / 2), &tr, &eq);
		rc = rc ?: cap(ch, &m);
		rc = rc == -ERANGE ? 0 : rc;   /* a clipped point still reads: it shows as INL */
		const float gb = (float)c->b_gain_q15[ch][step] / 32768.0f;

		if (rc == 0 && gb > 0.0f) {
			ab_max = MAX(ab_max, fabsf((float)A2K_ZERO_CODE + gb * (s_cap_odd - (float)A2K_ZERO_CODE) +
						   (float)c->b_add[ch][step] / A2K_METER_ZERO_Q - m));
		}
		tru[i] = tr;
		se_max = MAX(se_max, s_cap_se);
		rd[i] = reading_uv(c, ch, step, m);
		fit_add(&f, tr, rd[i], 1.0f);
	}
	if (rc || fit_solve(&f, &a, &b)) {
		return rc ?: -EINVAL;
	}
	for (int i = 0; i < VER_POINTS; i++) {
		const float d = fabsf(rd[i] - (a * tru[i] + b));

		if (d > inl) {
			inl = d;
			worst = i;
		}
	}
	v->mv = scope_vdiv_mv(step);
	v->ab_mcode = MILLI(ab_max);
	v->gain_ppm = (int32_t)lroundf((a - 1.0f) * 1e6f);
	v->off_mcode = MILLI((rd[VER_POINTS / 2] - tru[VER_POINTS / 2]) / upc);   /* the point at the AWG's 0: what the cal trimmed */
	v->inl_mcode = MILLI(inl / upc);
	v->span_mcode = MILLI((tru[VER_POINTS - 1] - tru[0]) / upc);
	v->inl_ppm_span = v->span_mcode ? (int32_t)((int64_t)v->inl_mcode * 1000000 / v->span_mcode) : 0;
	v->worst_mv = (int32_t)(tru[worst] / 1000.0f);
	v->gain_checked = v->mv >= NOISY_MV && v->span_mcode >= 2 * GAIN_MIN_CODES * 1000;
	/* the AWG's own deviation at levels inside this range's span widens the limit; below 0.5 V the AWG's DMM-measured
	 * deviation is DMM-digit limited, so one DAC LSB (2.5 V / 4096 x 1.1) stands in */
	int32_t awg_dev = AWG_LSB_UV;

	for (int i = 0; lv >= 500 && s_va.ran && i < AWG_VER_POINTS; i++) {
		if (labs(s_va.pt_mv[i]) <= lv) {
			awg_dev = MAX(awg_dev, labs(s_va.dev_uv[i]));
		}
	}
	v->lim_inl_mcode = LIM_INL_MCODE + MILLI((float)awg_dev / upc + 3.0f * se_max);
	v->lim_off_mcode = LIM_OFF_MCODE + MILLI(3.0f * se_max);
	v->se_mcode = MILLI(se_max);
	/* slope noise: the two ends of the span each carry se_max; 3 sigma of their difference over the span */
	v->lim_gain_ppm = LIM_GAIN_PPM + (int32_t)(3.0e6f * 1.414f * se_max / MAX(fabsf(tru[VER_POINTS - 1] - tru[0]) / upc, 1.0f));
	v->pass = v->inl_mcode <= v->lim_inl_mcode && labs(v->off_mcode) <= v->lim_off_mcode &&
		  (!v->gain_checked || labs(v->gain_ppm) <= v->lim_gain_ppm);
	LOG_INF("cal: verify CH%u %u mV: gain %d ppm off %d mcode inl %d mcode (limit %d) span %d mcode, A-B %d mcode: %s", ch + 1, v->mv,
		v->gain_ppm, v->off_mcode, v->inl_mcode, v->lim_inl_mcode, v->span_mcode, v->ab_mcode, v->pass ? "PASS" : "FAIL");
	return 0;
}

/* ---- session (instrument state around a run) ---- */

struct session {
	struct scope_setup setup;
	struct awg_cfg awg;
	enum dmm_func dmm;
	bool was_running, held;
};

static int session_begin(struct session *s)
{
	scope_setup_get(&s->setup);
	s->awg = *awg_cfg();
	s->dmm = dmm_func_get();
	s->was_running = scope_acq_running();
	int rc = scope_acq_cal_begin();

	if (rc) {
		return rc;
	}
	s->held = true;
	/* AWG: DC from a sine of zero amplitude */
	rc = awg_set_type(A2K_AWG_SINE) ?: awg_set_peak_mv(0) ?: awg_set_offset_mv(0) ?: awg_enable(true);
	for (unsigned int ch = 0; ch < 2; ch++) {   /* an off channel is disconnected; AC or GND would hide the test levels */
		scope_ch_set_on(ch, true);
		scope_ch_set_coupling(ch, SCOPE_CPL_DC);
	}
	return rc;
}

static void session_end(struct session *s)
{
	awg_set_offset_mv(s->awg.off_mv);
	awg_set_peak_mv(s->awg.peak_mv);
	awg_set_type(s->awg.type);
	awg_set_freq(s->awg.freq_hz);
	awg_enable(s->awg.on);
	dmm_func_set(s->dmm);
	scope_setup_apply(&s->setup);   /* range, timebase, trigger as before; the afe re-applies the stored words */
	if (s->held) {
		scope_acq_cal_end();
		if (s->was_running) {
			scope_acq_start();
		}
	}
}

static int save_records(bool awg_too)
{
	const bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	int rc = awg_too ? persist_cal_save(UFM_ID_CAL_AWG) : 0;

	rc = rc ?: persist_cal_save(UFM_ID_CAL_SCOPE);
	if (rc == -ENOSPC) {   /* log full: rewrite the live records into a fresh UFM */
		rc = persist_compact();
	}
	ufm_arm_writes(was);
	return rc;
}

/* AWG vs DMM, then every calibrated channel and range; a failed record is marked invalid (and saved so). */
static int verify_all(void)
{
	int rc;

	memset(s_v, 0, sizeof(s_v));
	memset(&s_va, 0, sizeof(s_va));
	s_vstate = VER_RUNNING;
	stage_begin("verify awg");
	rc = verify_awg();
	stage_end();
	stage_begin("verify scope");
	for (unsigned int ch = 0; ch < 2 && rc == 0; ch++) {
		s_vscope_ran[ch] = false;
		if (!(persist_cal_scope()->ch_mask & BIT(ch))) {
			continue;
		}
		s_vscope_pass[ch] = true;
		for (int step = NSTEP - 1; rc == 0 && step >= 0; step--) {
			msg("verify CH%u %u mV", ch + 1, scope_vdiv_mv((unsigned int)step));
			rc = verify_range(ch, (unsigned int)step);
			s_vscope_pass[ch] &= s_v[ch][step].pass;
		}
		s_vscope_ran[ch] = rc == 0;
	}
	stage_end();
	if (rc) {
		s_vstate = VER_NONE;
		snprintf(s_vmsg, sizeof(s_vmsg), "NONE aborted %d", rc);
		return rc;
	}
	bool scope_ok = true;
	int nfail = 0, worst_ch = 0, worst_step = 0;

	for (unsigned int ch = 0; ch < 2; ch++) {
		scope_ok &= !s_vscope_ran[ch] || s_vscope_pass[ch];
		for (int step = 0; s_vscope_ran[ch] && step < NSTEP; step++) {
			nfail += !s_v[ch][step].pass;
			if (s_v[ch][step].inl_mcode > s_v[worst_ch][worst_step].inl_mcode) {
				worst_ch = (int)ch;
				worst_step = step;
			}
		}
	}
	const uint8_t cmask = persist_cal_scope()->ch_mask;

	s_vstate = (s_va.pass && scope_ok) ? VER_PASS : VER_FAIL;
	snprintf(s_vmsg, sizeof(s_vmsg), "%s awg dev %d uV, %d range fails, worst inl %d mcode @ CH%d %u mV%s",
		 s_vstate == VER_PASS ? "PASS" : "FAIL", s_va.max_dev_uv, nfail, s_v[worst_ch][worst_step].inl_mcode,
		 worst_ch + 1, s_v[worst_ch][worst_step].mv, (cmask & BIT(1)) ? "" : ", CH2 uncal");
	LOG_INF("cal: verify %s", s_vmsg);
	if (!s_va.pass || !scope_ok) {
		if (!s_va.pass) {
			persist_cal_awg()->valid = 0;
		}
		if (!scope_ok) {
			persist_cal_scope()->valid = 0;
		}
		(void)save_records(!s_va.pass);
	}
	return 0;
}

/* ---- text views: stored record, what the last run changed, last verify (screen, shell and SCPI share these) ---- */

/* v is scaled by 10^dec (dec >= 1) */
static const char *sfx(char *b, size_t n, int32_t v, unsigned int dec, bool plus)
{
	static const int32_t p10[] = { 1, 10, 100, 1000, 10000 };
	const int32_t a = labs(v);

	snprintf(b, n, "%s%d.%0*d", v < 0 ? "-" : (plus ? "+" : ""), (int)(a / p10[dec]), (int)dec, (int)(a % p10[dec]));
	return b;
}

static const char *vdiv_txt(char *b, size_t n, unsigned int step)
{
	const unsigned int mv = scope_vdiv_mv(step);

	if (mv >= 1000) {
		snprintf(b, n, "%uV", mv / 1000);
	} else {
		snprintf(b, n, "%umV", mv);
	}
	return b;
}

/* Record before the last successful cal run; with none, the nominal values (stock typical words, unity gain). */
static struct { struct persist_cal_scope sc; struct persist_cal_awg aw; bool prev; } s_base;

static void base_set(const struct persist_cal_scope *o, const struct persist_cal_awg *a)
{
	s_base.sc = *o;
	s_base.aw = *a;
	s_base.prev = o->ch_mask != 0;
}

uint16_t cal_nominal_word(unsigned int step)
{
	return NOM_WORD[MIN(step, NSTEP - 1u)];
}

static uint16_t base_word(unsigned int ch, unsigned int s)
{
	return s_base.prev && (s_base.sc.ch_mask & BIT(ch)) && s_base.sc.dac[ch][s] ? s_base.sc.dac[ch][s] : NOM_WORD[s];
}

static int base_zero(unsigned int ch, unsigned int s)
{
	return s_base.prev && (s_base.sc.ch_mask & BIT(ch)) ? s_base.sc.offset[ch][s] : 0;
}

static uint16_t base_gain(unsigned int ch, unsigned int s)
{
	return s_base.prev && (s_base.sc.ch_mask & BIT(ch)) && s_base.sc.gain_q15[ch][s] ? s_base.sc.gain_q15[ch][s] : 0x8000;
}

static bool base_awg(void) { return s_base.prev && s_base.aw.gain_q15 != 0; }

/* Changes below these are inside the repeatability of one run (0.5 code, 0.2 % scope gain, 0.1 % AWG gain, 1 mV) */
#define DIFF_CODE_X10     5
#define DIFF_ZERO_Q       8     /* 1/16 code */
#define DIFF_GAIN_X1e4    20
#define DIFF_AWG_GAIN_X1e4 10
#define DIFF_AWG_OFF_UV   1000
#define DIFF_NITEMS       (2 * 2 * NSTEP + 2 * 2 + 2)

/* 0 = not applicable, 1 = unchanged, 2 = changed (text in buf) */
static int diff_item(unsigned int k, char *buf, size_t n)
{
	const struct persist_cal_scope *c = persist_cal_scope();
	char a[12], b[12], d[12], e[12], v[8];

	if (k < 4 * NSTEP) {
		const unsigned int ch = k / (2 * NSTEP), s = (k / 2) % NSTEP;

		if (!(c->ch_mask & BIT(ch)) || !c->dac[ch][s]) {
			return 0;
		}
		vdiv_txt(v, sizeof(v), s);
		if (k % 2 == 0) {
			const int dw = (int)c->dac[ch][s] - (int)base_word(ch, s);
			const int dc = (int)lroundf((float)dw * 10.0f / a2k_cal_words_per_code((int)s));

			if (abs(dc) < DIFF_CODE_X10) {
				return 1;
			}
			snprintf(buf, n, "CH%u %s word %04x>%04x %+dw %sc", ch + 1, v, base_word(ch, s), c->dac[ch][s], dw,
				 sfx(a, sizeof(a), dc, 1, true));
			return 2;
		}
		const int z0 = base_zero(ch, s), z1 = c->offset[ch][s];

		if (abs(z1 - z0) < DIFF_ZERO_Q) {
			return 1;
		}
		snprintf(buf, n, "CH%u %s zero %s>%s d%sc", ch + 1, v, sfx(a, sizeof(a), z0 * 100 / A2K_METER_ZERO_Q, 2, true),
			 sfx(b, sizeof(b), z1 * 100 / A2K_METER_ZERO_Q, 2, true),
			 sfx(d, sizeof(d), (z1 - z0) * 100 / A2K_METER_ZERO_Q, 2, true));
		return 2;
	}
	if (k < 4 * NSTEP + 4) {
		const unsigned int ch = (k - 4 * NSTEP) / 2, g = (k - 4 * NSTEP) % 2, s = g ? GROUP_LO_LAST + 1 : 0;

		if (!(c->ch_mask & BIT(ch)) || !c->gain_q15[ch][s]) {
			return 0;
		}
		const int g0 = base_gain(ch, s), g1 = c->gain_q15[ch][s];
		const int pc = (int)lroundf(((float)g1 / (float)g0 - 1.0f) * 10000.0f);

		if (abs(pc) < DIFF_GAIN_X1e4) {
			return 1;
		}
		snprintf(buf, n, "CH%u gain %s %s>%s %s%%", ch + 1, g ? "HI" : "LO", sfx(a, sizeof(a), g0 * 10000 / 32768, 4, false),
			 sfx(b, sizeof(b), g1 * 10000 / 32768, 4, false), sfx(d, sizeof(d), pc, 2, true));
		return 2;
	}
	const struct persist_cal_awg *w = persist_cal_awg();

	if (!w->gain_q15) {
		return 0;
	}
	if (k == 4 * NSTEP + 4) {
		const int g0 = base_awg() ? s_base.aw.gain_q15 : 0x8000, g1 = w->gain_q15;
		const int pc = (int)lroundf(((float)g1 / (float)g0 - 1.0f) * 10000.0f);

		if (abs(pc) < DIFF_AWG_GAIN_X1e4) {
			return 1;
		}
		snprintf(buf, n, "AWG gain %s>%s %s%%", sfx(a, sizeof(a), g0 * 10000 / 32768, 4, false),
			 sfx(b, sizeof(b), g1 * 10000 / 32768, 4, false), sfx(d, sizeof(d), pc, 2, true));
		return 2;
	}
	const int o0 = base_awg() ? s_base.aw.offset_uv : 0, o1 = w->offset_uv;

	if (abs(o1 - o0) < DIFF_AWG_OFF_UV) {
		return 1;
	}
	snprintf(buf, n, "AWG offs %s>%s mV d%s", sfx(a, sizeof(a), o0 / 100, 1, true), sfx(b, sizeof(b), o1 / 100, 1, true),
		 sfx(e, sizeof(e), (o1 - o0) / 100, 1, true));
	return 2;
}

bool cal_diff_line(unsigned int idx, char *buf, size_t n)
{
	if (!persist_cal_scope()->ch_mask) {
		snprintf(buf, n, "No cal record");
		return idx == 0;
	}
	if (idx == 0) {
		if (s_base.prev) {
			snprintf(buf, n, "Changed vs previous cal");
		} else {
			snprintf(buf, n, "Changed vs nominal (no previous)");
		}
		return true;
	}
	unsigned int want = idx - 1, same = 0;

	for (unsigned int k = 0; k < DIFF_NITEMS; k++) {
		const int r = diff_item(k, buf, n);

		if (r == 2 && want-- == 0) {
			return true;
		}
		same += r == 1;
	}
	if (want == 0) {
		snprintf(buf, n, "%u values unchanged", same);
		return true;
	}
	return false;
}

static void ymdhm(uint32_t t, char *b, size_t n)
{
	const int64_t z = (int64_t)(t / 86400) + 719468;
	const int64_t era = z / 146097, doe = z - era * 146097;
	const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	const int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
	const int y = (int)(yoe + era * 400 + (m <= 2));

	snprintf(b, n, "%04d-%02d-%02d %02u:%02u UTC", y, m, d, (t % 86400) / 3600, (t % 3600) / 60);
}

static int worst_inl_mcode(void)
{
	int w = 0;

	for (unsigned int ch = 0; ch < 2; ch++) {
		for (unsigned int i = 0; s_vscope_ran[ch] && i < NSTEP; i++) {
			w = MAX(w, s_v[ch][i].inl_mcode);
		}
	}
	return w;
}

bool cal_show_line(unsigned int idx, char *buf, size_t n)
{
	const struct persist_cal_scope *c = persist_cal_scope();
	const struct persist_cal_awg *w = persist_cal_awg();
	char a[12], b[12], v[8];

	if (idx < 5) {
		switch (idx) {
		case 0:
			if (!c->ch_mask) {
				snprintf(buf, n, "No cal record");
			} else {
				snprintf(buf, n, "Cal record %s  run #%u", c->valid ? "VALID" : "INVALID", (unsigned)c->cond.seq);
			}
			return true;
		case 1:
			if (c->cond.unix_s) {
				ymdhm(c->cond.unix_s, buf, n);
			} else {
				snprintf(buf, n, "date unknown");
			}
			return true;
		case 2:
			if (c->cond.temp_c10 == INT16_MIN) {
				snprintf(buf, n, "temp ?  vbat %u mV", c->cond.vbat_mv);
			} else {
				char vb[12];

				if (c->cond.vbat_mv) {
					snprintf(vb, sizeof(vb), "%u mV", c->cond.vbat_mv);
				} else {
					snprintf(vb, sizeof(vb), "none");
				}
				snprintf(buf, n, "temp ~%s C  vbat %s", sfx(a, sizeof(a), c->cond.temp_c10, 1, false), vb);
			}
			return true;
		case 3:
			snprintf(buf, n, "AWG gain %s  offset %s mV%s", sfx(a, sizeof(a), w->gain_q15 * 10000 / 32768, 4, false),
				 sfx(b, sizeof(b), w->offset_uv / 100, 1, true), w->valid ? "" : " INVALID");
			return true;
		default:
			if (s_vstate == VER_PASS || s_vstate == VER_FAIL) {
				snprintf(buf, n, "Verify %s, worst INL %sc", s_vstate == VER_PASS ? "PASS" : "FAIL",
					 sfx(a, sizeof(a), worst_inl_mcode() / 10, 2, false));
			} else {
				snprintf(buf, n, "Verify: none since boot");
			}
			return true;
		}
	}
	unsigned int r = idx - 5;

	for (unsigned int ch = 0; ch < 2; ch++) {
		if (!(c->ch_mask & BIT(ch))) {
			if (c->ch_mask && r-- == 0) {
				snprintf(buf, n, "CH%u UNCAL: nominal gain and zero", ch + 1);
				return true;
			}
			continue;
		}
		if (r == 0) {
			snprintf(buf, n, "CH%u gain LO %s  HI %s", ch + 1,
				 sfx(a, sizeof(a), c->gain_q15[ch][0] * 10000 / 32768, 4, false),
				 sfx(b, sizeof(b), c->gain_q15[ch][GROUP_LO_LAST + 1] * 10000 / 32768, 4, false));
			return true;
		}
		if (r <= NSTEP) {
			const unsigned int s = r - 1;

			snprintf(buf, n, "CH%u %-5s word %04x  zero %sc", ch + 1, vdiv_txt(v, sizeof(v), s), c->dac[ch][s],
				 sfx(a, sizeof(a), c->offset[ch][s] * 100 / A2K_METER_ZERO_Q, 2, true));
			return true;
		}
		r -= NSTEP + 1;
	}
	return false;
}

bool cal_verify_line(unsigned int idx, char *buf, size_t n)
{
	char a[12], b[12], d[12], v[8];

	if (idx == 0) {
		if (s_vstate == VER_PASS || s_vstate == VER_FAIL) {
			snprintf(buf, n, "Verify %s  AWG dev %s mV  %s s", s_vstate == VER_PASS ? "PASS" : "FAIL",
				 sfx(a, sizeof(a), s_va.max_dev_uv / 100, 1, false), sfx(b, sizeof(b), (int32_t)s_run_ms / 100, 1, false));
		} else {
			snprintf(buf, n, "Verify: none since boot");
		}
		return true;
	}
	if (s_vstate != VER_PASS && s_vstate != VER_FAIL) {
		return false;
	}
	unsigned int r = idx - 1;

	for (unsigned int ch = 0; ch < 2; ch++) {
		if (!s_vscope_ran[ch]) {
			continue;
		}
		if (r < NSTEP) {
			const unsigned int s = NSTEP - 1 - r;
			const struct vrow *w = &s_v[ch][s];

			if (w->gain_checked) {
				sfx(b, sizeof(b) - 1, w->gain_ppm / 100, 2, true);
				strcat(b, "%");
			} else {
				strcpy(b, "n/a");
			}
			snprintf(buf, n, "CH%u %-5s INL %sc  gain %s  off %sc%s", ch + 1, vdiv_txt(v, sizeof(v), s),
				 sfx(a, sizeof(a), w->inl_mcode / 10, 2, false), b,
				 sfx(d, sizeof(d), w->off_mcode / 10, 2, true), w->pass ? "" : " FAIL");
			return true;
		}
		r -= NSTEP;
	}
	return false;
}

/* ---- run ---- */

enum job { JOB_CAL, JOB_VERIFY };

static void run(void *p1, void *p2, void *p3)
{
	static struct persist_cal_scope sc;
	static struct persist_cal_awg aw;
	const uint32_t unix_s = (uint32_t)(uintptr_t)p1;
	const enum job job = (enum job)(uintptr_t)p2;
	struct persist_cal_scope old_sc = *persist_cal_scope();
	struct persist_cal_awg old_aw = *persist_cal_awg();
	struct session ses = { 0 };
	const uint32_t seq = old_sc.cond.seq + 1;
	int rc;

	ARG_UNUSED(p3);
	s_t0 = k_uptime_get();
	s_nstage = 0;
	s_total_ms = 0;
	s_run_ms = 0;
	s_stage_no = 0;
	if (job == JOB_CAL) {
		s_skip_rc = 0;
	}
	s_stage_n = job == JOB_CAL ? 5 : 2;
	s_verify_only = job == JOB_VERIFY;
	s_cur_stage = "";
	s_limit_ms = job == JOB_CAL ? CAL_LIMIT_MS + VER_LIMIT_MS : VER_LIMIT_MS;
	rc = session_begin(&ses);
	if (job == JOB_CAL && rc == 0) {
		memset(&sc, 0, sizeof(sc));
		memset(&aw, 0, sizeof(aw));
		sc.ver = PERSIST_VER_SCOPE;
		conditions(&sc.cond, unix_s, seq);
		conditions(&aw.cond, unix_s, seq);
		persist_cal_scope()->valid = 0;   /* raw readings: no gain, zero trim or offset word */
		stage_begin("awg");
		rc = stage_awg(&aw);
		if (rc == 0) {
			*persist_cal_awg() = aw;   /* the AWG is the reference from here on, with its levels corrected */
		}
		stage_end();
		stage_begin("scope");
		for (unsigned int ch = 0; ch < 2 && rc == 0; ch++) {
			rc = stage_scope(ch, &sc);
			if (rc && rc != -ECANCELED && ch > 0) {   /* CH1 is required; a later channel that fails stays uncal */
				s_skip_rc = rc;
				LOG_ERR("cal: CH%u not calibrated (%d)", ch + 1, rc);
				rc = 0;
			}
		}
		s_cur_ch = UINT_MAX;
		stage_end();
		if (rc == 0 && !sc.ch_mask) {
			rc = -ENODEV;
		}
		if (rc == 0) {
			sc.valid = 1;
			base_set(&old_sc, &old_aw);
			*persist_cal_scope() = sc;
			stage_begin("store");
			rc = save_records(true);
			stage_end();
		}
		s_total_ms = (uint32_t)(k_uptime_get() - s_t0);
		if (rc == 0) {
			rc = verify_all();   /* last stage; a failed verify marks the records invalid */
		} else {
			*persist_cal_scope() = old_sc;
			*persist_cal_awg() = old_aw;
		}
	} else if (rc == 0) {
		rc = verify_all();
	}
	session_end(&ses);
	s_run_ms = (uint32_t)(k_uptime_get() - s_t0);
	if (job == JOB_VERIFY) {
		s_total_ms = (uint32_t)(k_uptime_get() - s_t0);
	}
	if (rc == -ECANCELED) {
		s_state = CAL_ABORTED;
		snprintf(s_msg, sizeof(s_msg), "aborted");
	} else if (rc) {
		s_state = CAL_FAILED;
		snprintf(s_msg, sizeof(s_msg), "failed %d", rc);
	} else {
		s_state = CAL_DONE;
		snprintf(s_msg, sizeof(s_msg), "done %u ms, verify %s%s", s_total_ms, s_vstate == VER_PASS ? "PASS" : "FAIL",
			 s_skip_rc == -ENODATA ? ", CH2 uncal: no signal" : s_skip_rc ? ", CH2 uncal: failed" : "");
	}
	LOG_INF("cal: %s (whole run %lld ms)", s_msg, k_uptime_get() - s_t0);
}

static int start(uint32_t unix_s, enum job job)
{
	if (s_state == CAL_RUNNING) {
		return -EBUSY;
	}
	s_abort = false;
	s_state = CAL_RUNNING;
	snprintf(s_msg, sizeof(s_msg), "starting");
	k_thread_create(&s_thread, s_stack, K_THREAD_STACK_SIZEOF(s_stack), run, (void *)(uintptr_t)unix_s,
			(void *)(uintptr_t)job, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(&s_thread, "cal");
	return 0;
}

int cal_run_start(uint32_t unix_s) { return start(unix_s, JOB_CAL); }
int cal_verify_start(void) { return start(0, JOB_VERIFY); }
void cal_run_abort(void) { s_abort = true; }
enum cal_state cal_run_state(void) { return s_state; }
const char *cal_run_msg(void) { return s_msg; }
bool cal_run_active(void) { return s_state == CAL_RUNNING; }
const char *cal_verify_msg(void) { return s_vstate == VER_RUNNING ? "RUNNING" : s_vmsg; }

void cal_run_progress(struct cal_progress *p)
{
	p->state = s_state;
	p->verify_only = s_verify_only;
	p->stage_no = (uint8_t)s_stage_no;
	p->stage_n = (uint8_t)s_stage_n;
	p->stage = s_cur_stage;
	p->elapsed_ms = s_state == CAL_RUNNING ? (uint32_t)(k_uptime_get() - s_t0) : s_run_ms;
	snprintf(p->step, sizeof(p->step), "%s", s_msg);
}

bool cal_stage_time(unsigned int idx, const char **name, uint32_t *ms)
{
	if (idx >= s_nstage) {
		return false;
	}
	*name = s_stage[idx].name;
	*ms = s_stage[idx].ms;
	return true;
}

void cal_result_get(struct cal_result *r)
{
	memset(r, 0, sizeof(*r));
	r->ran = s_vstate == VER_PASS || s_vstate == VER_FAIL;
	r->pass = s_vstate == VER_PASS;
	r->awg_pass = s_va.pass;
	r->awg_dev_uv = s_va.max_dev_uv;
	r->total_ms = s_run_ms;
	for (unsigned int ch = 0; ch < 2; ch++) {
		r->ch_ran[ch] = r->ran && s_vscope_ran[ch];
		for (unsigned int i = 0; i < NSTEP; i++) {
			const struct vrow *v = &s_v[ch][i];

			r->r[ch][i] = (struct cal_range){ v->mv, v->gain_ppm, v->off_mcode, v->inl_mcode, v->gain_checked, v->pass };
		}
	}
}

#else

int cal_run_start(uint32_t unix_s) { ARG_UNUSED(unix_s); return -ENOTSUP; }
int cal_verify_start(void) { return -ENOTSUP; }
void cal_run_abort(void) {}
uint16_t cal_nominal_word(unsigned int step) { ARG_UNUSED(step); return 0x8000; }
enum cal_state cal_run_state(void) { return CAL_IDLE; }
const char *cal_run_msg(void) { return "not built"; }
bool cal_run_active(void) { return false; }
const char *cal_verify_msg(void) { return "NONE not built"; }
void cal_run_progress(struct cal_progress *p) { memset(p, 0, sizeof(*p)); p->stage = ""; }
bool cal_stage_time(unsigned int idx, const char **name, uint32_t *ms) { ARG_UNUSED(idx); ARG_UNUSED(name); ARG_UNUSED(ms); return false; }
void cal_result_get(struct cal_result *r) { memset(r, 0, sizeof(*r)); }
bool cal_show_line(unsigned int idx, char *buf, size_t n) { ARG_UNUSED(idx); ARG_UNUSED(buf); ARG_UNUSED(n); return false; }
bool cal_diff_line(unsigned int idx, char *buf, size_t n) { ARG_UNUSED(idx); ARG_UNUSED(buf); ARG_UNUSED(n); return false; }
bool cal_verify_line(unsigned int idx, char *buf, size_t n) { ARG_UNUSED(idx); ARG_UNUSED(buf); ARG_UNUSED(n); return false; }

#endif

#if defined(CONFIG_SHELL) && defined(CONFIG_AW2_UFM) && defined(CONFIG_AW2_AWG) && defined(CONFIG_AW2_DMM)

static int cmd_run(const struct shell *sh, size_t argc, char **argv)
{
	int rc = cal_run_start(argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 0);

	shell_print(sh, "cal run: %d", rc);
	return rc;
}

static int cmd_verify(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	int rc = cal_verify_start();

	shell_print(sh, "cal verify: %d", rc);
	return rc;
}

static int cmd_blind(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	s_blind = !strcmp(argv[1], "off") ? -1 : (int)strtol(argv[1], NULL, 0) - 1;
	shell_print(sh, "cal blind: %d", s_blind + 1);
	return 0;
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
	for (unsigned int i = 0; i < s_nstage; i++) {
		shell_print(sh, "  stage %-14s %u ms", s_stage[i].name, s_stage[i].ms);
	}
	shell_print(sh, "  cal stages (awg..store) %u ms", s_total_ms);
	shell_print(sh, "awg: valid %u gain q15 %u offset %d uV  (seq %u, %d.%d C, %u mV, unix %u)", a->valid,
		    a->gain_q15, (int)a->offset_uv, (unsigned)a->cond.seq, a->cond.temp_c10 / 10, abs(a->cond.temp_c10) % 10,
		    a->cond.vbat_mv, (unsigned)a->cond.unix_s);
	shell_print(sh, "scope: valid %u ch_mask %u (seq %u, %d.%d C, %u mV, unix %u)", s->valid, s->ch_mask,
		    (unsigned)s->cond.seq, s->cond.temp_c10 / 10, abs(s->cond.temp_c10) % 10, s->cond.vbat_mv,
		    (unsigned)s->cond.unix_s);
	for (unsigned int ch = 0; ch < 2; ch++) {
		for (unsigned int i = 0; (s->ch_mask & BIT(ch)) && i < PERSIST_STEPS; i++) {
			shell_print(sh, "  CH%u step %u: word %04x gain %u zero %d, adc B gain %u add %d", ch + 1, i, s->dac[ch][i],
				    s->gain_q15[ch][i], s->offset[ch][i], s->b_gain_q15[ch][i], s->b_add[ch][i]);
		}
	}
	return 0;
}

/* last verify: per range gain error, offset, INL */
static int cmd_vtable(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	shell_print(sh, "verify: %s", cal_verify_msg());
	if (s_va.ran) {
		shell_print(sh, "VA awg max_dev_uv %d worst_mv %d slope_ppm %d limit_uv %d %s", s_va.max_dev_uv, s_va.worst_mv,
			    s_va.gain_ppm, s_va.lim_uv, s_va.pass ? "PASS" : "FAIL");
	}
	for (unsigned int ch = 0; ch < 2; ch++) {
		for (int i = NSTEP - 1; s_vscope_ran[ch] && i >= 0; i--) {
			const struct vrow *v = &s_v[ch][i];

			shell_print(sh, "VR CH%u mv %u gain_ppm %d%s off_mcode %d inl_mcode %d inl_ppm_span %d span_mcode %d "
				    "worst_mv %d lim_inl_mcode %d lim_off_mcode %d se_mcode %d %s", ch + 1, v->mv, v->gain_ppm,
				    v->gain_checked ? "" : "(n/a)", v->off_mcode, v->inl_mcode, v->inl_ppm_span, v->span_mcode,
				    v->worst_mv, v->lim_inl_mcode, v->lim_off_mcode, v->se_mcode,
				    v->pass ? "PASS" : "FAIL");
		}
	}
	return 0;
}

static int print_lines(const struct shell *sh, bool (*line)(unsigned int, char *, size_t))
{
	char b[64];

	for (unsigned int i = 0; line(i, b, sizeof(b)); i++) {
		shell_print(sh, "%s", b);
	}
	return 0;
}

static int cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return print_lines(sh, cal_show_line);
}

static int cmd_diff(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return print_lines(sh, cal_diff_line);
}

static int cmd_times(const struct shell *sh, size_t argc, char **argv)
{
	const char *name;
	uint32_t ms;

	ARG_UNUSED(argc); ARG_UNUSED(argv);
	for (unsigned int i = 0; cal_stage_time(i, &name, &ms); i++) {
		shell_print(sh, "%s %u ms", name, ms);
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_cal,
	SHELL_CMD_ARG(run, NULL, "run [unix_time]: AWG vs DMM, scope vs AWG per range, store, verify", cmd_run, 1, 1),
	SHELL_CMD(verify, NULL, "verify the stored cal (linearity per range, AWG vs DMM) without recalibrating", cmd_verify),
	SHELL_CMD(vtable, NULL, "last verify results", cmd_vtable),
	SHELL_CMD(show, NULL, "stored cal record as text", cmd_show),
	SHELL_CMD(diff, NULL, "what the last run changed vs the record before it", cmd_diff),
	SHELL_CMD(times, NULL, "stage times of the last run", cmd_times),
	SHELL_CMD_ARG(blind, NULL, "blind <1|2|off>: that channel's cal stage sees 0 V (tests the no-signal check)", cmd_blind, 2, 0),
	SHELL_CMD(abort, NULL, "stop a running calibration", cmd_abort),
	SHELL_CMD(status, NULL, "state, stage times, stored cal records", cmd_status),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(cal, &sub_cal, "calibration (awto-2000#246)", NULL);
#endif

#include "cal_run.h"
#include "cal_priv.h"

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

#include "a2k_board/battery.h"
#include "a2k_board/power.h"

LOG_MODULE_DECLARE(a2k_cal, LOG_LEVEL_INF);

/* Offset words that centre 0 V on CH1 and DAC words per ADC code, per range: typical values of the stock calibration
 * (docs/hantek/calibration-process.md). Only the starting point and the slope: the zero is measured. */
static const uint16_t CAL_NOM_WORD[NSTEP] = { 0x823f, 0x843f, 0x8aff, 0x95ff, 0xac7f, 0x822f, 0x845f, 0x88bf, 0x963f, 0xac7f };

int cal_dmm_select(enum dmm_func f)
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
		if (cal_chk()) {
			return cal_chk();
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
int cal_ref_uv(float *uv, float *lsb_uv) { return dmm_uv(uv, lsb_uv); }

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
static int cal_blind = -1;      /* shell `cal blind <ch>`: that channel's stage plays 0 V while the model assumes mv (bench test of the no-signal check) */
unsigned int cal_cur_ch;   /* channel of the running scope stage */

void cal_blind_set(int ch)
{
	cal_blind = ch;
}

int cal_awg_dc(int mv, float *true_uv, float *eq_uv)
{
	int rc = awg_set_offset_mv(cal_blind >= 0 && (unsigned int)cal_blind == cal_cur_ch ? 0 : mv);

	k_msleep(AWG_SETTLE_MS);
	*true_uv = awg_true_uv(mv, eq_uv);
	return rc ?: cal_chk();
}

/* y = a * x + b by weighted least squares. */
void cal_fit_add(struct fit *f, float x, float y, float w)
{
	f->x[f->n] = x;
	f->y[f->n] = y;
	f->w[f->n++] = w;
}

int cal_fit_solve(const struct fit *f, float *a, float *b)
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

void cal_conditions(struct persist_cal_cond *c, uint32_t unix_s, uint32_t seq)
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
int cal_stage_awg(struct persist_cal_awg *out)
{
	static const int dcv_mv[] = { -LEVEL_MAX_MV, 0, LEVEL_MAX_MV };
	static const int mv_mv[] = { 0, 300 };
	struct fit f = { 0 };
	float uv, lsb, eq, tr, a, b;
	int rc = 0;

	persist_cal_awg()->valid = 0;   /* nominal maths while measuring */
	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(dcv_mv); i++) {
		rc = cal_dmm_select(DMM_FN_DCV) ?: cal_awg_dc(dcv_mv[i], &tr, &eq) ?: cal_ref_uv(&uv, &lsb);
		cal_fit_add(&f, eq, uv, 1.0f);
		LOG_INF("cal: awg dcv %d mV: eq %d uV dmm %d uV", dcv_mv[i], (int)eq, (int)uv);
	}
	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(mv_mv); i++) {
		rc = cal_dmm_select(DMM_FN_MV) ?: cal_awg_dc(mv_mv[i], &tr, &eq) ?: cal_ref_uv(&uv, &lsb);
		cal_fit_add(&f, eq, uv, 100.0f);   /* 0.1 mV digits: weight = (1 mV / 0.1 mV)^2 */
		LOG_INF("cal: awg mV %d mV: eq %d uV dmm %d uV", mv_mv[i], (int)eq, (int)uv);
	}
	if (rc || cal_fit_solve(&f, &a, &b)) {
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
float cal_cap_se, cal_cap_odd;   /* odd-byte (slice B) mean of the last cal_cap(), logged: the interleave mismatch */   /* standard error of the last cal_cap() mean: sd of the frame means / sqrt(frames) */

int cal_cap(unsigned int ch, float *mean)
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
	cal_cap_odd = sum_b / CAP_FRAMES;
	*mean = sum / CAP_FRAMES;
	cal_cap_se = sqrtf(MAX(sq / CAP_FRAMES - *mean * *mean, 0.0f) / (CAP_FRAMES - 1));
	return cal_chk() ?: (clip ? -ERANGE : 0);
}

float cal_uv_per_code(unsigned int step)
{
	return (float)scope_vdiv_mv(step) * 40.0f;   /* 25 codes per div */
}

int cal_level_mv(unsigned int step)
{
	const int mv = (int)scope_vdiv_mv(step);
	const int x2 = mv >= NOISY_MV ? LEVEL_DIV_X2 : mv >= 2 * 10 ? 3 : 2;

	return MIN(mv * x2 / 2, LEVEL_MAX_MV);
}

/* Zero word for one range: nominal word, measure, change by error / slope, confirm. Further captures only while the
 * confirm is still outside tolerance (the table slope was off): the slope is then taken from the last two points. */
static int zero_range(unsigned int ch, unsigned int step, float v0_uv, uint16_t *word, float *m_final, float *mo_final)
{
	const float want = (float)A2K_ZERO_CODE + v0_uv / cal_uv_per_code(step);
	float cpw = 1.0f / a2k_cal_words_per_code((int)step), m = 0, mprev = 0, err = 0;
	uint16_t w = CAL_NOM_WORD[step], wprev = w;
	bool clip = false;

	for (int it = 0; it < ZERO_STEPS; it++) {
		int rc = fpga_offset_set(ch, w);

		k_msleep(PWM_SETTLE_MS);
		rc = rc ?: cal_cap(ch, &m);
		clip = rc == -ERANGE;
		if (rc && !clip) {
			return rc;
		}
		err = m - want;
		LOG_INF("cal: CH%u %u mV: word %04x mean %d/1000 (odd bytes %d/1000) err %d/1000 code%s", ch + 1, scope_vdiv_mv(step),
			w, MILLI(m), MILLI(cal_cap_odd), MILLI(err), clip ? " (clipped)" : "");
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
	float mo = cal_cap_odd;

	for (int i = 1; i < ZERO_AVG_CAPS; i++) {   /* the trim carries the residual: average the drift */
		float x;
		int rc = cal_cap(ch, &x);

		if (rc && rc != -ERANGE) {   /* noise at 10-20 mV/div touches 0 / 255 now and then; symmetric, so the mean holds */
			return rc;
		}
		m += x;
		mo += cal_cap_odd;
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
	const int lv = cal_level_mv(step);
	float tp, tn, eq, mp, mn, mpb, mnb;
	int rc = cal_awg_dc(lv, &tp, &eq) ?: cal_cap(ch, &mp);

	mpb = cal_cap_odd;
	rc = rc ?: cal_awg_dc(-lv, &tn, &eq) ?: cal_cap(ch, &mn);
	mnb = cal_cap_odd;
	if (rc) {
		return rc;
	}
	r->span = mp - mn;
	r->spanb = mpb - mnb;
	r->a = r->span / ((tp - tn) / cal_uv_per_code(step));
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

int cal_stage_scope(unsigned int ch, struct persist_cal_scope *sc)
{
	struct range_res rr[NSTEP] = { 0 };
	float wsum[2] = { 0, 0 }, asum[2] = { 0, 0 }, bsum[2] = { 0, 0 }, v0, eq;
	int rc;

	cal_cur_ch = ch;
	rc = cal_awg_dc(0, &v0, &eq);
	rc = rc ?: signal_probe(ch);
	rc = rc ?: cal_awg_dc(0, &v0, &eq);
	for (int step = NSTEP - 1; rc == 0 && step >= 0; step--) {
		const unsigned int s = (unsigned int)step;

		cal_msg("CH%u %u mV", ch + 1, scope_vdiv_mv(s));
		scope_ch_set_vdiv(ch, s);
		rc = zero_range(ch, s, v0, &rr[s].word, &rr[s].m0, &rr[s].m0b);
		if (rc == 0 && scope_vdiv_mv(s) >= NOISY_MV && (float)cal_level_mv(s) * 25.0f / (float)scope_vdiv_mv(s) >= (float)GAIN_MIN_CODES) {
			float tr;

			rc = level_range(ch, s, &rr[s]) ?: cal_awg_dc(0, &tr, &eq);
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
		const float res = gain * (rr[s].m0 - (float)A2K_ZERO_CODE) - v0 / cal_uv_per_code(s);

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

uint16_t cal_nominal_word(unsigned int step)
{
	return CAL_NOM_WORD[MIN(step, NSTEP - 1u)];
}

#endif

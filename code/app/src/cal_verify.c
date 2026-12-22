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

LOG_MODULE_DECLARE(a2k_cal, LOG_LEVEL_INF);

/* Calibrated reading of a raw mean, uV: gain about 128 and the zero trim, as meter.c applies them. */
/* Limits. Noise: the standard error of each 20-frame mean (s_cap_se) is measured per range; limits add 3 of it.
 * Basis of each limit: docs/hantek/code-facts-app-lib.md (cal_run.c). Gain limit applies only where +-level covers GAIN_MIN_CODES. */
#define LIM_INL_MCODE     1000   /* + 3 x the standard error of the range's means + the AWG's deviation inside the span */
#define LIM_OFF_MCODE     500    /* + 3 x the standard error */
#define LIM_GAIN_PPM      10000  /* + 3 sigma of the slope from the standard error */
/* AWG vs DMM limit: basis in docs/hantek/code-facts-app-lib.md (cal_run.c), awto-2000#246 */
#define AWG_LSB_UV        700
#define LIM_AWG_UV        20000

struct vrow cal_v[2][NSTEP];
struct cal_vawg cal_va;
bool cal_vscope_ran[2];
static bool s_vscope_pass[2];
char cal_vmsg[96] = "NONE";
enum cal_vstate cal_vstate = VER_NONE;

static float reading_uv(const struct persist_cal_scope *c, unsigned int ch, unsigned int step, float raw)
{
	const float g = (float)c->gain_q15[ch][step] / 32768.0f;
	const float codes = g * (raw - (float)A2K_ZERO_CODE) - (float)c->offset[ch][step] / A2K_METER_ZERO_Q;

	return codes * cal_uv_per_code(step);
}

static int verify_awg(void)
{
	static const int pts[AWG_VER_POINTS] = { -2000, -1200, -600, 0, 600, 1200, 2000 };
	struct fit f = { 0 };
	float a, b, dev_max = 0, lsb_max = 0, tr, eq, lsb, uv[AWG_VER_POINTS], tru[AWG_VER_POINTS];
	int rc = cal_dmm_select(DMM_FN_DCV), worst = 0;

	for (int i = 0; rc == 0 && i < AWG_VER_POINTS; i++) {
		rc = cal_awg_dc(pts[i], &tr, &eq) ?: cal_ref_uv(&uv[i], &lsb);
		tru[i] = tr;
		lsb_max = MAX(lsb_max, lsb);
		cal_fit_add(&f, tr, uv[i], 1.0f);
	}
	if (rc || cal_fit_solve(&f, &a, &b)) {
		return rc ?: -EINVAL;
	}
	for (int i = 0; i < AWG_VER_POINTS; i++) {
		const float d = fabsf(uv[i] - tru[i]);

		cal_va.pt_mv[i] = pts[i];
		cal_va.dev_uv[i] = (int32_t)(uv[i] - tru[i]);
		LOG_INF("cal: verify awg %d mV: true %d dmm %d dev %d uV", pts[i], (int)tru[i], (int)uv[i], (int)(uv[i] - tru[i]));
		if (d > dev_max) {
			dev_max = d;
			worst = pts[i];
		}
	}
	cal_va.max_dev_uv = (int32_t)dev_max;
	cal_va.worst_mv = worst;
	cal_va.gain_ppm = (int32_t)lroundf((a - 1.0f) * 1e6f);
	cal_va.lim_uv = LIM_AWG_UV + (int32_t)(2.0f * lsb_max);
	cal_va.pass = cal_va.max_dev_uv <= cal_va.lim_uv;
	cal_va.ran = true;
	LOG_INF("cal: verify awg: max dev %d uV @ %d mV (limit %d), slope vs model %d ppm: %s", cal_va.max_dev_uv, worst,
		cal_va.lim_uv, cal_va.gain_ppm, cal_va.pass ? "PASS" : "FAIL");
	return 0;
}

/* AWG at VER_POINTS levels across +-cal_level_mv() (clipped to the AWG range): calibrated reading vs the true output. */
static int verify_range(unsigned int ch, unsigned int step)
{
	const struct persist_cal_scope *c = persist_cal_scope();
	const int lv = cal_level_mv(step);
	const float upc = cal_uv_per_code(step);
	struct fit f = { 0 };
	float tru[VER_POINTS], rd[VER_POINTS], m, tr, eq, a, b, inl = 0, se_max = 0, ab_max = 0;
	struct vrow *v = &cal_v[ch][step];
	int worst = 0;

	scope_ch_set_vdiv(ch, step);
	int rc = fpga_offset_set(ch, c->dac[ch][step]);

	k_msleep(PWM_SETTLE_MS);
	for (int i = 0; rc == 0 && i < VER_POINTS; i++) {
		rc = cal_awg_dc(lv * (i - VER_POINTS / 2) / (VER_POINTS / 2), &tr, &eq);
		rc = rc ?: cal_cap(ch, &m);
		rc = rc == -ERANGE ? 0 : rc;   /* a clipped point still reads: it shows as INL */
		const float gb = (float)c->b_gain_q15[ch][step] / 32768.0f;

		if (rc == 0 && gb > 0.0f) {
			ab_max = MAX(ab_max, fabsf((float)A2K_ZERO_CODE + gb * (cal_cap_odd - (float)A2K_ZERO_CODE) +
						   (float)c->b_add[ch][step] / A2K_METER_ZERO_Q - m));
		}
		tru[i] = tr;
		se_max = MAX(se_max, cal_cap_se);
		rd[i] = reading_uv(c, ch, step, m);
		cal_fit_add(&f, tr, rd[i], 1.0f);
	}
	if (rc || cal_fit_solve(&f, &a, &b)) {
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

	for (int i = 0; lv >= 500 && cal_va.ran && i < AWG_VER_POINTS; i++) {
		if (labs(cal_va.pt_mv[i]) <= lv) {
			awg_dev = MAX(awg_dev, labs(cal_va.dev_uv[i]));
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

/* AWG vs DMM, then every calibrated channel and range; a failed record is marked invalid (and saved so). */
int cal_verify_all(void)
{
	int rc;

	memset(cal_v, 0, sizeof(cal_v));
	memset(&cal_va, 0, sizeof(cal_va));
	cal_vstate = VER_RUNNING;
	cal_stage_begin("verify awg");
	rc = verify_awg();
	cal_stage_end();
	cal_stage_begin("verify scope");
	for (unsigned int ch = 0; ch < 2 && rc == 0; ch++) {
		cal_vscope_ran[ch] = false;
		if (!(persist_cal_scope()->ch_mask & BIT(ch))) {
			continue;
		}
		s_vscope_pass[ch] = true;
		for (int step = NSTEP - 1; rc == 0 && step >= 0; step--) {
			cal_msg("verify CH%u %u mV", ch + 1, scope_vdiv_mv((unsigned int)step));
			rc = verify_range(ch, (unsigned int)step);
			s_vscope_pass[ch] &= cal_v[ch][step].pass;
		}
		cal_vscope_ran[ch] = rc == 0;
	}
	cal_stage_end();
	if (rc) {
		cal_vstate = VER_NONE;
		snprintf(cal_vmsg, sizeof(cal_vmsg), "NONE aborted %d", rc);
		return rc;
	}
	bool scope_ok = true;
	int nfail = 0, worst_ch = 0, worst_step = 0;

	for (unsigned int ch = 0; ch < 2; ch++) {
		scope_ok &= !cal_vscope_ran[ch] || s_vscope_pass[ch];
		for (int step = 0; cal_vscope_ran[ch] && step < NSTEP; step++) {
			nfail += !cal_v[ch][step].pass;
			if (cal_v[ch][step].inl_mcode > cal_v[worst_ch][worst_step].inl_mcode) {
				worst_ch = (int)ch;
				worst_step = step;
			}
		}
	}
	const uint8_t cmask = persist_cal_scope()->ch_mask;

	cal_vstate = (cal_va.pass && scope_ok) ? VER_PASS : VER_FAIL;
	snprintf(cal_vmsg, sizeof(cal_vmsg), "%s awg dev %d uV, %d range fails, worst inl %d mcode @ CH%d %u mV%s",
		 cal_vstate == VER_PASS ? "PASS" : "FAIL", cal_va.max_dev_uv, nfail, cal_v[worst_ch][worst_step].inl_mcode,
		 worst_ch + 1, cal_v[worst_ch][worst_step].mv, (cmask & BIT(1)) ? "" : ", CH2 uncal");
	LOG_INF("cal: verify %s", cal_vmsg);
	if (!cal_va.pass || !scope_ok) {
		if (!cal_va.pass) {
			persist_cal_awg()->valid = 0;
		}
		if (!scope_ok) {
			persist_cal_scope()->valid = 0;
		}
		(void)cal_save_records(!cal_va.pass);
	}
	return 0;
}

#endif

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
static struct { struct persist_cal_scope sc; struct persist_cal_awg aw; bool prev; } cal_base;

void cal_base_set(const struct persist_cal_scope *o, const struct persist_cal_awg *a)
{
	cal_base.sc = *o;
	cal_base.aw = *a;
	cal_base.prev = o->ch_mask != 0;
}

static uint16_t base_word(unsigned int ch, unsigned int s)
{
	return cal_base.prev && (cal_base.sc.ch_mask & BIT(ch)) && cal_base.sc.dac[ch][s] ? cal_base.sc.dac[ch][s] : cal_nominal_word(s);
}

static int base_zero(unsigned int ch, unsigned int s)
{
	return cal_base.prev && (cal_base.sc.ch_mask & BIT(ch)) ? cal_base.sc.offset[ch][s] : 0;
}

static uint16_t base_gain(unsigned int ch, unsigned int s)
{
	return cal_base.prev && (cal_base.sc.ch_mask & BIT(ch)) && cal_base.sc.gain_q15[ch][s] ? cal_base.sc.gain_q15[ch][s] : 0x8000;
}

static bool base_awg(void) { return cal_base.prev && cal_base.aw.gain_q15 != 0; }

/* Changes below these are inside the repeatability of one run (docs/hantek/code-facts-app-lib.md, cal_run.c) */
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
		const int g0 = base_awg() ? cal_base.aw.gain_q15 : 0x8000, g1 = w->gain_q15;
		const int pc = (int)lroundf(((float)g1 / (float)g0 - 1.0f) * 10000.0f);

		if (abs(pc) < DIFF_AWG_GAIN_X1e4) {
			return 1;
		}
		snprintf(buf, n, "AWG gain %s>%s %s%%", sfx(a, sizeof(a), g0 * 10000 / 32768, 4, false),
			 sfx(b, sizeof(b), g1 * 10000 / 32768, 4, false), sfx(d, sizeof(d), pc, 2, true));
		return 2;
	}
	const int o0 = base_awg() ? cal_base.aw.offset_uv : 0, o1 = w->offset_uv;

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
		if (cal_base.prev) {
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
		for (unsigned int i = 0; cal_vscope_ran[ch] && i < NSTEP; i++) {
			w = MAX(w, cal_v[ch][i].inl_mcode);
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
			if (cal_vstate == VER_PASS || cal_vstate == VER_FAIL) {
				snprintf(buf, n, "Verify %s, worst INL %sc", cal_vstate == VER_PASS ? "PASS" : "FAIL",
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
		if (cal_vstate == VER_PASS || cal_vstate == VER_FAIL) {
			snprintf(buf, n, "Verify %s  AWG dev %s mV  %s s", cal_vstate == VER_PASS ? "PASS" : "FAIL",
				 sfx(a, sizeof(a), cal_va.max_dev_uv / 100, 1, false), sfx(b, sizeof(b), (int32_t)cal_run_ms / 100, 1, false));
		} else {
			snprintf(buf, n, "Verify: none since boot");
		}
		return true;
	}
	if (cal_vstate != VER_PASS && cal_vstate != VER_FAIL) {
		return false;
	}
	unsigned int r = idx - 1;

	for (unsigned int ch = 0; ch < 2; ch++) {
		if (!cal_vscope_ran[ch]) {
			continue;
		}
		if (r < NSTEP) {
			const unsigned int s = NSTEP - 1 - r;
			const struct vrow *w = &cal_v[ch][s];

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


#endif

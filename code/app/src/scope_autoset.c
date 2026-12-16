#include "scope_autoset.h"

#include <zephyr/sys/util.h>
#include "a2k/dsp/autoset.h"
#include "a2k/dsp/meas_all.h"
#include "scope_cfg.h"
#include "a2k/dsp/scale.h"

#define ROUNDS 4   /* stock classifies V/div in up to four rounds */

static struct {
	bool     on;
	bool     horizontal;   /* second stage */
	uint8_t  round;
	uint32_t after;        /* only frames started after this count reflect the settings */
} a;

bool scope_autoset_active(void)
{
	return a.on;
}

void scope_autoset_start(void)
{
	struct scope_cfg c;
	uint8_t level, edge;

	scope_cfg_get(&c);
	c.sweep = SCOPE_SWEEP_AUTO;
	c.hpos = 0;
	c.disp = SCOPE_DISP_YT;
	scope_cfg_set(&c);
	scope_acq_get_trigger(&level, &edge);
	scope_acq_set_trigger(level, FPGA_EDGE_RISING);
	if (scope_acq_get_timebase() >= A2K_TB_ROLL_FIRST) {
		scope_acq_set_timebase(SCOPE_ACQ_TB_DEFAULT);
	}
	a.on = true;
	a.horizontal = false;
	a.round = 0;
	a.after = scope_acq_started();
	scope_acq_start();
}

static void span(const uint8_t *s, int *mn, int *mx)
{
	*mn = 255;
	*mx = 0;
	for (size_t i = 0; i < FPGA_CAPTURE_DEPTH; i++) {
		*mn = MIN(*mn, s[i]);
		*mx = MAX(*mx, s[i]);
	}
}

static void settle(void)
{
	a.after = scope_acq_started();
}

static void finish(unsigned int src)
{
	scope_set_trig_src(src);
	scope_acq_trigger_50();
	a.on = false;
}

/* Vertical stage; true once every channel fits (or the rounds are used up). */
static bool vertical(const struct scope_frame *f)
{
	struct scope_cfg c;
	uint16_t mv[SCOPE_VDIV_STEPS];
	bool changed = false;

	scope_cfg_get(&c);
	for (unsigned int i = 0; i < SCOPE_VDIV_STEPS; i++) {
		mv[i] = scope_vdiv_mv(i);
	}
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {   /* frame taken at another range: wait for the next */
		if (c.ch[ch].on && (ch ? f->mv_per_div2 && f->mv_per_div2 != scope_vdiv_mv(c.ch[ch].vdiv) :
				    f->mv_per_div != scope_vdiv_mv(c.ch[ch].vdiv))) {
			return false;
		}
	}
	for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
		int mn, mx;

		if (!c.ch[ch].on || (ch && !f->mv_per_div2)) {
			continue;
		}
		span(ch ? f->s2 : f->s, &mn, &mx);
		int next = a2k_autoset_vdiv(mv, SCOPE_VDIV_STEPS, c.ch[ch].vdiv, mn, mx);

		if (next != c.ch[ch].vdiv) {
			scope_ch_set_vdiv(ch, next);
			changed = true;
		}
	}
	if (changed && ++a.round < ROUNDS) {
		settle();
		return false;
	}
	return true;
}

void scope_autoset_frame(const struct scope_frame *f)
{
	if (!a.on || f->start <= a.after) {
		return;
	}
	if (!a.horizontal) {
		if (!vertical(f)) {
			return;
		}
		a.horizontal = true;
		a.round = 0;
		if (a.after != scope_acq_started() || f->start <= a.after) {
			return;
		}
	}
	/* horizontal: the stronger channel sets the timebase from its period */
	int mn0, mx0, mn1 = 128, mx1 = 128;
	struct scope_cfg c;

	scope_cfg_get(&c);
	span(f->s, &mn0, &mx0);
	if (f->mv_per_div2) {
		span(f->s2, &mn1, &mx1);
	}
	unsigned int src = (c.ch[1].on && f->mv_per_div2 && (mx1 - mn1 > mx0 - mn0 || !c.ch[0].on)) ? 1 : 0;
	struct a2k_meas_all m;

	a2k_meas_all(src ? f->s2 : f->s, FPGA_CAPTURE_DEPTH, &m);
	if (a.round + 1 >= ROUNDS) {
		finish(src);
		return;
	}
	a.round++;
	if (m.ok[A2K_M_PERIOD]) {
		int tb = a2k_autoset_tb(m.v[A2K_M_PERIOD] * f->ts * 1e9f);

		if (tb < 0 || tb >= A2K_TB_ROLL_FIRST || tb == f->tb) {
			finish(src);
			return;
		}
		scope_acq_set_timebase(tb);
	} else if (m.ok[A2K_M_PKPK] && m.v[A2K_M_PKPK] >= (float)A2K_AUTOSET_SMALL_PP * 0.5f &&
		   f->tb + 3 < A2K_TB_ROLL_FIRST) {
		scope_acq_set_timebase(f->tb + 3);   /* no period in view: slower by a decade */
	} else {
		finish(src);
		return;
	}
	settle();
}

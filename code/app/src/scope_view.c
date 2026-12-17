#include "scope_view.h"

#include <stdbool.h>
#include <string.h>
#include <math.h>
#include "a2k/dsp/meas_all.h"
#include "a2k/dsp/scale.h"
#include "scope_acq.h"
#include "scope_cfg.h"

static struct scope_view s_view;
static bool s_init;

const char *scope_mfn_name(unsigned int mfn)
{
	static const char * const n[] = { "Menu", "Save", "Cursor", "Force", "Trig50" };

	return n[mfn < SCOPE_MFN_COUNT ? mfn : 0];
}

void scope_view_defaults(void)
{
	memset(&s_view, 0, sizeof(s_view));
	s_view.meas[0].item = A2K_M_FREQ;
	s_view.meas[1].item = A2K_M_PKPK;
	s_view.meas[2].item = A2K_M_MEAN;
	s_view.meas[3].item = A2K_M_RMS;
	s_view.cur_pos[0][0] = 96;    /* volt A, B: about +-1 div about the centre */
	s_view.cur_pos[0][1] = 160;
	s_view.cur_pos[1][0] = 85;    /* time A, B: -2 / +2 div about the centre */
	s_view.cur_pos[1][1] = 170;
	s_init = true;
}

struct scope_view *scope_view(void)
{
	if (!s_init) {
		scope_view_defaults();
	}
	return &s_view;
}

static float cur_unit(const struct scope_cfg *c, bool time, unsigned int ch)
{
	return time ? (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f
		    : scope_vdiv_mv(c->ch[ch].vdiv) / 1000.0f * (float)scope_probe_x(c->ch[ch].probe);
}

float scope_view_cur_value(const struct scope_cfg *c, bool time, unsigned int ch, uint8_t pos)
{
	float p = (float)pos / 255.0f;

	if (time) {
		return (p * A2K_HDIV - A2K_HDIV / 2.0f + (float)c->hpos / SCOPE_HPOS_UNIT) * cur_unit(c, true, ch);
	}
	return ((0.5f - p) * A2K_VDIV - (float)scope_acq_vpos_view(c->ch[ch].vpos) / A2K_CODES_PER_DIV) * cur_unit(c, false, ch);
}

int scope_view_cur_pos(const struct scope_cfg *c, bool time, unsigned int ch, float value)
{
	float d = value / cur_unit(c, time, ch), p;

	if (time) {
		p = (d - (float)c->hpos / SCOPE_HPOS_UNIT + A2K_HDIV / 2.0f) / A2K_HDIV;
	} else {
		p = 0.5f - (d + (float)scope_acq_vpos_view(c->ch[ch].vpos) / A2K_CODES_PER_DIV) / A2K_VDIV;
	}
	if (!(p >= -0.01f && p <= 1.01f)) {   /* also NaN */
		return -1;
	}
	int pos = (int)lroundf(p * 255.0f);

	return pos < 0 || pos > 255 ? -1 : pos;
}

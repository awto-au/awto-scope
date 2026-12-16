#include "scope_view.h"

#include <stdbool.h>
#include <string.h>
#include "a2k/dsp/meas_all.h"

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

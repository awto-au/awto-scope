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
#include "a2k/dsp/scale.h"
#if defined(CONFIG_AW2_UFM)
#include "a2k_board/persist.h"
#endif

/* Position moves the trace in the offset DAC where the channel has a cal zero word; without one it shifts the view. */
/* A higher word raises the code (bench, awto-2000#319). */
#define VPOS_WORD_SIGN 1.0f

int scope_acq_vpos_view(int vpos)
{
#ifdef CONFIG_AW2_UFM
	return persist_cal_scope()->valid ? 0 : vpos;
#else
	return vpos;
#endif
}


/* word = zero word + sign * (codes / gain) * words per code; dividing by the gain makes N codes move N corrected codes. */
bool scope_acq_vpos_word(unsigned int ch, int vpos, uint16_t mv_per_div, bool invert, uint16_t *word)
{
#ifdef CONFIG_AW2_UFM
	const struct persist_cal_scope *c = persist_cal_scope();
	const int step = a2k_cal_step(mv_per_div);

	if (!c->valid || ch >= 2 || step < 0 || !c->dac[ch][step]) {
		return false;
	}
	const uint16_t g = c->gain_q15[ch][step] ? c->gain_q15[ch][step] : A2K_CAL_UNITY;
	const float raw = (float)(invert ? -vpos : vpos) * (float)A2K_CAL_UNITY / (float)g;

	*word = (uint16_t)CLAMP(lroundf((float)c->dac[ch][step] + VPOS_WORD_SIGN * raw * a2k_cal_words_per_code(step)),
				0, 0xFFFF);
	return true;
#else
	ARG_UNUSED(ch); ARG_UNUSED(vpos); ARG_UNUSED(mv_per_div); ARG_UNUSED(invert); ARG_UNUSED(word);
	return false;
#endif
}

/* Stored scope cal gain for the channel and range (awto-2000#246); unity until a cal record exists. */
uint16_t scope_acq_cal_gain(unsigned int mode, unsigned int ch, uint16_t mv_per_div)
{
	ARG_UNUSED(mode);
#ifdef CONFIG_AW2_UFM
	const struct persist_cal_scope *c = persist_cal_scope();
	const int step = a2k_cal_step(mv_per_div);

	if (c->valid && ch < 2 && step >= 0 && c->gain_q15[ch][step]) {
		return c->gain_q15[ch][step];
	}
#else
	ARG_UNUSED(ch); ARG_UNUSED(mv_per_div);
#endif
	return A2K_CAL_UNITY;
}

static bool s_trim_off;

void acq_trim_set(bool off)
{
	s_trim_off = off;
}

/* ADC B onto ADC A from the cal record, keyed by mode, channel and range; unity / 0 until the cal ran (awto-2000#340). */
void scope_acq_adc_b(unsigned int mode, unsigned int ch, uint16_t mv_per_div, struct a2k_adc_b *t)
{
	*t = (struct a2k_adc_b){ A2K_CAL_UNITY, 0 };
#ifdef CONFIG_AW2_UFM
	const struct persist_cal_scope *c = persist_cal_scope();
	const int step = a2k_cal_step(mv_per_div);

	if (!s_trim_off && mode == 0 && c->valid && ch < 2 && step >= 0 && c->b_gain_q15[ch][step]) {   /* dual mode: not calibrated yet */
		t->g_q15 = c->b_gain_q15[ch][step];
		t->add = c->b_add[ch][step];
	}
#else
	ARG_UNUSED(mode); ARG_UNUSED(ch); ARG_UNUSED(mv_per_div);
#endif
}

uint16_t scope_acq_gain_ch(unsigned int ch)
{
	struct fpga_afe a;

	return scope_acq_cal_gain(0, ch, fpga_afe_get(ch, &a) ? FPGA_AFE_DEFAULT.mv_per_div : a.mv_per_div);
}

uint16_t scope_acq_gain(void)
{
	return scope_acq_gain_ch(0);
}

/* Volts per ADC code of the trigger source at its V/div and probe. */
static float level_v_per_code(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const unsigned int src = scope_acq_trig_src();

	return a2k_volts_per_code(scope_vdiv_mv(c.ch[src].vdiv)) * (float)scope_probe_x(c.ch[src].probe);
}

/* The level is in the corrected codes the position DAC moves, so the position offset is part of the conversion. */
int scope_acq_level_from_volts(float volts, uint8_t *code)
{
	const unsigned int src = scope_acq_trig_src();
	float c = roundf(A2K_ZERO_CODE + scope_acq_vpos_dac(src) + volts / level_v_per_code());

	if (c >= 0 && c <= 255) {
		c = a2k_cal_inv(scope_acq_gain_ch(src), (int)c);
	}
	if (!(c >= SCOPE_ACQ_LEVEL_MIN && c <= SCOPE_ACQ_LEVEL_MAX)) {
		return -ERANGE;
	}
	*code = (uint8_t)c;
	return 0;
}

float scope_acq_level_to_volts(uint8_t code)
{
	const unsigned int src = scope_acq_trig_src();

	return (a2k_cal_fwd(scope_acq_gain_ch(src), code) - A2K_ZERO_CODE - scope_acq_vpos_dac(src)) * level_v_per_code();
}

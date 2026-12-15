#include "a2k/dsp/cal.h"


#define ZERO 128

static const uint16_t s_mv[A2K_CAL_STEPS] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };

void a2k_cal_unity(struct a2k_cal *c)
{
	for (unsigned int i = 0; i < A2K_CAL_MODES * A2K_CAL_CHANNELS * A2K_CAL_STEPS; i++) {
		(&c->gain[0][0][0])[i] = A2K_CAL_UNITY;
	}
}

void a2k_cal_set_gain(struct a2k_cal *c, unsigned int idx, float g)
{
	if (idx >= A2K_CAL_MODES * A2K_CAL_CHANNELS * A2K_CAL_STEPS) {
		return;
	}
	/* Stock gains are near 1.0; outside 0.5..2 (or NaN, erased flash) is not a calibration. */
	(&c->gain[0][0][0])[idx] = (g >= 0.5f && g < 2.0f) ?
		(uint16_t)(g * (float)A2K_CAL_UNITY + 0.5f) : A2K_CAL_UNITY;
}

int a2k_cal_step(uint16_t mv_per_div)
{
	for (int i = 0; i < A2K_CAL_STEPS; i++) {
		if (s_mv[i] == mv_per_div) {
			return i;
		}
	}
	return -1;
}

uint16_t a2k_cal_gain(const struct a2k_cal *c, unsigned int mode, unsigned int ch, int step)
{
	if (!c || mode >= A2K_CAL_MODES || ch >= A2K_CAL_CHANNELS || step < 0 || step >= A2K_CAL_STEPS) {
		return A2K_CAL_UNITY;
	}
	return c->gain[mode][ch][step];
}

/* Round to nearest, ties away from zero. */
static int mulq15(int d, uint16_t g)
{
	int32_t p = d * (int32_t)g;

	return (p + (p < 0 ? -0x4000 : 0x4000)) / 0x8000;
}

int a2k_cal_fwd(uint16_t gain, int code)
{
	return ZERO + mulq15(code - ZERO, gain);
}

int a2k_cal_inv(uint16_t gain, int code)
{
	int32_t d = (code - ZERO) * 0x8000;
	int32_t h = gain / 2;

	return ZERO + (d + (d < 0 ? -h : h)) / (int32_t)gain;
}

void a2k_cal_apply(uint16_t gain, uint8_t *s, size_t n)
{
	if (gain == A2K_CAL_UNITY) {
		return;
	}
	for (size_t i = 0; i < n; i++) {
		int v = a2k_cal_fwd(gain, s[i]);

		s[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
	}
}

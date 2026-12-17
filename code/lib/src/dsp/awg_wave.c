#include "a2k/dsp/awg_wave.h"

#include <math.h>

#define DDS_HZ 250000000ULL   /* V07 word = hz * 2^32 / 250 MHz */

uint32_t a2k_awg_freq_max(unsigned type)
{
	switch (type) {
	case A2K_AWG_SQUARE: return 10000000u;
	case A2K_AWG_RAMP:   return 1000000u;
	case A2K_AWG_TRAP:   return 5000000u;
	default:             return 25000000u;   /* sine, arb */
	}
}

uint32_t a2k_awg_freq_step(uint32_t hz)
{
	if (hz < 1000) {
		return 1;
	}
	if (hz < 100001) {
		return 10;
	}
	return hz < 1000001 ? 100 : 10000;
}

uint32_t a2k_awg_freq_move(unsigned type, uint32_t hz, int dir, unsigned mult)
{
	const uint32_t max = a2k_awg_freq_max(type);
	uint64_t d;

	if (mult == 0) {
		mult = 1;
	}
	if (dir > 0) {
		d = (uint64_t)a2k_awg_freq_step(hz) * mult;
		return hz + d >= max ? max : (uint32_t)(hz + d);
	}
	d = (uint64_t)a2k_awg_freq_step(hz > 1 ? hz - 1 : 1) * mult;
	return hz <= A2K_AWG_FREQ_MIN + d ? A2K_AWG_FREQ_MIN : (uint32_t)(hz - d);
}

uint32_t a2k_awg_dds_word(uint32_t hz)
{
	return (uint32_t)(((uint64_t)hz << 32) / DDS_HZ);   /* truncates, as stock */
}

bool a2k_awg_duty_ok(const struct a2k_awg_shape *s)
{
	switch (s->type) {
	case A2K_AWG_SQUARE:
	case A2K_AWG_RAMP:
		return s->duty[0] >= 1 && s->duty[0] <= 99;
	case A2K_AWG_TRAP:
		return s->duty[0] && s->duty[1] && s->duty[2] &&
		       s->duty[0] + s->duty[1] + s->duty[2] <= 100;
	default:
		return true;
	}
}

/* v from -FULL..+FULL over n samples: k = 0 first, k = n-1 last */
static int16_t lerp(int16_t from, int16_t to, unsigned k, unsigned n)
{
	const int32_t den = n > 1 ? (int32_t)n - 1 : 1;

	return (int16_t)(from + ((int32_t)to - from) * (int32_t)k / den);
}

int16_t a2k_awg_sample(const struct a2k_awg_shape *s, unsigned i)
{
	const unsigned n = A2K_AWG_PTS;
	unsigned a, b, c;

	switch (s->type) {
	case A2K_AWG_SQUARE:
		return (i == 0 || i < n * s->duty[0] / 100) ? A2K_AWG_FULL : -A2K_AWG_FULL;
	case A2K_AWG_SINE:
		return (int16_t)(A2K_AWG_FULL * sinf(6.2831853f * (float)i / (float)n));
	case A2K_AWG_RAMP:
		a = n * s->duty[0] / 100;
		if (i < a) {
			return lerp(-A2K_AWG_FULL, A2K_AWG_FULL, i, a);
		}
		return lerp(A2K_AWG_FULL, -A2K_AWG_FULL, i - a, n - a);
	case A2K_AWG_TRAP:
		a = n * s->duty[0] / 100;   /* rise */
		b = n * s->duty[1] / 100;   /* high */
		c = n * s->duty[2] / 100;   /* fall */
		if (i < a) {
			return lerp(-A2K_AWG_FULL, A2K_AWG_FULL, i, a);
		}
		if (i < a + b) {
			return A2K_AWG_FULL;
		}
		if (i < a + b + c) {
			return lerp(A2K_AWG_FULL, -A2K_AWG_FULL, i - a - b, c);
		}
		return -A2K_AWG_FULL;
	default:
		return 0;
	}
}

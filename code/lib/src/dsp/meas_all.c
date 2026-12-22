/* 19 stock measurements. Levels: Vtop / Vbase = most populated code in the upper / lower half of
 * min..max; edges are timed between the low and high thresholds of base..top; periods from mid-level crossings. */
#include "a2k/dsp/meas_all.h"

#include <math.h>
#include <stddef.h>

#define ZERO_CODE 128.0f
#define MIN_AMP   8.0f    /* codes: below this top/base are noise and timing is not reported */

static const char * const names[A2K_M_COUNT] = {
	"Freq", "Period", "Mean", "Max", "Min", "Pk-Pk", "Vtop", "Vmid", "Vbase", "Vamp", "Rms",
	"Overshoot", "Preshoot", "Rise", "Fall", "+Width", "-Width", "+Duty", "-Duty",
};

const char *a2k_meas_name(unsigned int item)
{
	return item < A2K_M_COUNT ? names[item] : "";
}

/* Position (in samples, interpolated) where s crosses level going up (dir > 0) or down, from
 * index 'from'; -1 if none. *next = index to continue from. A crossing counts only after s was
 * hyst beyond the level on the far side since 'from' or the last crossing: noise and (min, max)
 * envelope pairs would chatter around the level otherwise. */
static float cross(const uint8_t *s, uint16_t n, uint16_t from, float level, float hyst, int dir, uint16_t *next)
{
	bool armed = false;

	for (uint16_t i = from; i + 1 < n; i++) {
		float a = s[i], b = s[i + 1];

		armed = armed || (dir > 0 ? a <= level - hyst : a >= level + hyst);
		if (armed && (dir > 0 ? (a < level && b >= level) : (a > level && b <= level))) {
			*next = i + 1;
			return i + (level - a) / (b - a);
		}
	}
	return -1.0f;
}

static float mode_in(const uint8_t *hist, int lo, int hi)
{
	int best = lo;

	for (int c = lo; c <= hi; c++) {
		if (hist[c] > hist[best]) {
			best = c;
		}
	}
	return (float)best;
}

/* Period, width, duty and edge times; levels already known. */
static void timing(const uint8_t *s, uint16_t n, float base, float amp, float mid, struct a2k_meas_all *o)
{
	/* mid-level crossings with amp / 8 hysteresis (as measure.c): noise and (min, max) pair frames */
	const float hy = amp / 8.0f;
	uint16_t nx = 0;
	float r1 = cross(s, n, 0, mid, hy, +1, &nx);
	float r2 = r1 < 0 ? -1.0f : cross(s, n, (uint16_t)(r1 + 1.0f), mid, hy, +1, &nx);
	uint16_t after_r1 = (uint16_t)(r1 < 0 ? 0 : r1 + 1.0f);
	float f_after = r1 < 0 ? -1.0f : cross(s, n, after_r1, mid, hy, -1, &nx);   /* fall after first rise */
	float lastr = r1;

	/* rising crossings: first, last and count give the mean period */
	int cycles = 0;
	uint16_t at = 0;

	while (true) {
		float x = cross(s, n, at, mid, hy, +1, &nx);

		if (x < 0) {
			break;
		}
		at = nx;
		lastr = x;
		cycles++;
	}
	if (cycles >= 2) {
		float period = (lastr - r1) / (float)(cycles - 1);

		o->v[A2K_M_PERIOD] = period;
		o->v[A2K_M_FREQ] = 1.0f / period;
		o->ok[A2K_M_PERIOD] = o->ok[A2K_M_FREQ] = true;
		if (f_after >= 0 && r2 >= 0) {
			o->v[A2K_M_PWIDTH] = f_after - r1;
			o->v[A2K_M_NWIDTH] = r2 - f_after;
			o->ok[A2K_M_PWIDTH] = o->ok[A2K_M_NWIDTH] = true;
			o->v[A2K_M_PDUTY] = (f_after - r1) / (r2 - r1) * 100.0f;
			o->v[A2K_M_NDUTY] = 100.0f - o->v[A2K_M_PDUTY];
			o->ok[A2K_M_PDUTY] = o->ok[A2K_M_NDUTY] = true;
		}
	}
	/* low-to-high threshold edge times, first edge of each direction */
	float lo = base + 0.1f * amp, hi = base + 0.9f * amp;
	uint16_t k = 0;
	float a = cross(s, n, 0, lo, 0.0f, +1, &k);

	if (a >= 0) {
		float b = cross(s, n, k - 1, hi, 0.0f, +1, &nx);

		if (b >= a) {
			o->v[A2K_M_RISE] = b - a;
			o->ok[A2K_M_RISE] = true;
		}
	}
	a = cross(s, n, 0, hi, 0.0f, -1, &k);
	if (a >= 0) {
		float b = cross(s, n, k - 1, lo, 0.0f, -1, &nx);

		if (b >= a) {
			o->v[A2K_M_FALL] = b - a;
			o->ok[A2K_M_FALL] = true;
		}
	}
}

void a2k_meas_all(const uint8_t *s, uint16_t n, struct a2k_meas_all *o)
{
	uint8_t hist[256] = { 0 };
	float sum = 0, sq = 0;
	int mn = 255, mx = 0;

	for (unsigned int i = 0; i < A2K_M_COUNT; i++) {
		o->ok[i] = false;
		o->v[i] = 0;
	}
	if (n < 2) {
		return;
	}
	for (uint16_t i = 0; i < n; i++) {
		float d = (float)s[i] - ZERO_CODE;

		sum += s[i];
		sq += d * d;
		mn = s[i] < mn ? s[i] : mn;
		mx = s[i] > mx ? s[i] : mx;
		if (hist[s[i]] < 255) {
			hist[s[i]]++;
		}
	}
	o->v[A2K_M_MEAN] = sum / n;
	o->v[A2K_M_MAX] = (float)mx;
	o->v[A2K_M_MIN] = (float)mn;
	o->v[A2K_M_PKPK] = (float)(mx - mn);
	o->v[A2K_M_RMS] = sqrtf(sq / n);
	for (unsigned int i = A2K_M_MEAN; i <= A2K_M_PKPK; i++) {
		o->ok[i] = true;
	}
	o->ok[A2K_M_RMS] = true;
	if ((float)(mx - mn) < MIN_AMP) {
		return;
	}
	int midc = (mx + mn) / 2;
	float top = mode_in(hist, midc + 1, mx);
	float base = mode_in(hist, mn, midc);
	float amp = top - base;
	float mid = (top + base) / 2.0f;

	o->v[A2K_M_VTOP] = top;
	o->v[A2K_M_VBASE] = base;
	o->v[A2K_M_VMID] = mid;
	o->v[A2K_M_VAMP] = amp;
	for (unsigned int i = A2K_M_VTOP; i <= A2K_M_VAMP; i++) {
		o->ok[i] = true;
	}
	if (amp < MIN_AMP) {
		return;
	}
	o->v[A2K_M_OVERSHOOT] = ((float)mx - top) / amp * 100.0f;
	o->v[A2K_M_PRESHOOT] = (base - (float)mn) / amp * 100.0f;
	o->ok[A2K_M_OVERSHOOT] = o->ok[A2K_M_PRESHOOT] = true;

	timing(s, n, base, amp, mid, o);
}

/* (min, max) pair record: levels from the pairs, timing from the pair midlines (min + max) / 2, whose noise
 * extremes cancel. Midline index i = pair i = bytes 2i, 2i + 1. */
void a2k_meas_all_env(const uint8_t *s, uint16_t n, struct a2k_meas_all *o)
{
	static const uint8_t timing[] = { A2K_M_FREQ, A2K_M_PERIOD, A2K_M_RISE, A2K_M_FALL,
					  A2K_M_PWIDTH, A2K_M_NWIDTH, A2K_M_PDUTY, A2K_M_NDUTY };
	uint8_t mid[A2K_MEAS_ENV_MAX / 2];
	struct a2k_meas_all e;
	const uint16_t np = (uint16_t)(n / 2u);

	a2k_meas_all(s, n, o);
	if (np < 2 || np > sizeof(mid)) {
		return;
	}
	for (uint16_t i = 0; i < np; i++) {
		mid[i] = (uint8_t)(((unsigned)s[2u * i] + s[2u * i + 1u] + 1u) / 2u);
	}
	a2k_meas_all(mid, np, &e);
	for (unsigned int k = 0; k < sizeof(timing); k++) {
		const unsigned int it = timing[k];
		const bool per_sample = it != A2K_M_PDUTY && it != A2K_M_NDUTY;   /* % stays, samples double */

		o->ok[it] = e.ok[it];
		o->v[it] = e.v[it] * (!per_sample ? 1.0f : it == A2K_M_FREQ ? 0.5f : 2.0f);
	}
}

float a2k_meas_scaled(unsigned int item, float v, float vpc, float ts, const char **unit)
{
	*unit = "V";
	switch (item) {
	case A2K_M_FREQ:
		*unit = "Hz";
		return v / ts;
	case A2K_M_PERIOD: case A2K_M_RISE: case A2K_M_FALL: case A2K_M_PWIDTH: case A2K_M_NWIDTH:
		*unit = "s";
		return v * ts;
	case A2K_M_OVERSHOOT: case A2K_M_PRESHOOT: case A2K_M_PDUTY: case A2K_M_NDUTY:
		*unit = "%";
		return v;
	case A2K_M_PKPK: case A2K_M_VAMP: case A2K_M_RMS:
		return v * vpc;                    /* spans and zero-referenced rms */
	default:
		return (v - ZERO_CODE) * vpc;      /* absolute levels */
	}
}

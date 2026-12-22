/* Ported from OpenScope-2C53T firmware/src/ui/scope_measure.c (GPL-3). Pure C, host-tested
 * by code/scripts/host_tests.py. */
#include "a2k/dsp/measure.h"

#include <math.h>
#include <string.h>

/* Histogram walk: drop up to n/200 (>= 1) samples from each tail; noise tails inflate raw pp. */
static void trimmed_span(const uint16_t *hist, uint16_t n, uint8_t smin, uint8_t smax,
			 uint8_t *lo_out, uint8_t *hi_out)
{
	uint16_t trim = n / 200u ? n / 200u : 1u;
	uint16_t lo = smin, hi = smax;
	uint32_t acc = 0;

	while (lo < hi && acc + hist[lo] <= trim) {
		acc += hist[lo++];
	}
	acc = 0;
	while (hi > lo && acc + hist[hi] <= trim) {
		acc += hist[hi--];
	}
	*lo_out = (uint8_t)lo;
	*hi_out = (uint8_t)hi;
}

struct crossings {
	uint16_t n, first, last;   /* count; sample index at/after the first and last crossing */
	float xfirst, xlast;       /* interpolated crossing positions */
};

static void crossing(struct crossings *c, uint16_t i, float x)
{
	if (c->n++ == 0u) {
		c->first = i;
		c->xfirst = x;
	}
	c->last = i;
	c->xlast = x;
}

/* Schmitt crossings about mid, both directions; levels doubled so odd min+max needs no rounding.
 * State starts from s[0], so the record opening high or low is not a crossing. */
static void cycles_and_duty(const uint8_t *s, uint16_t n, a2k_measure_t *out)
{
	uint16_t mid2 = (uint16_t)out->min + out->max;
	uint16_t hyst2 = out->pp / 4u < 2u ? 2u : out->pp / 4u;   /* 2 * max(pp/8, 1) */
	uint16_t hi2 = mid2 + hyst2;
	uint16_t lo2 = mid2 > hyst2 ? (uint16_t)(mid2 - hyst2) : 0u;
	bool above = 2u * s[0] >= hi2;
	struct crossings r = { 0 }, f = { 0 };

	for (uint16_t i = 1; i < n; i++) {
		uint16_t s2 = 2u * s[i], p2 = 2u * s[i - 1];

		/* previous sample is on the far side of the threshold: interpolate between them */
		if (!above && s2 >= hi2) {
			above = true;
			crossing(&r, i, (float)(i - 1u) + (float)(hi2 - p2) / (float)(s2 - p2));
		} else if (above && s2 <= lo2) {
			above = false;
			crossing(&f, i, (float)(i - 1u) + (float)(p2 - lo2) / (float)(p2 - s2));
		}
	}
	out->cycles = r.n > f.n ? r.n : f.n;
	out->cycles_valid = r.n >= 2u || f.n >= 2u;

	/* Period: whole periods spanned by each direction, pooled. */
	float span = 0.0f;
	uint16_t periods = 0;

	if (r.n >= 2u) {
		span += r.xlast - r.xfirst;
		periods += r.n - 1u;
	}
	if (f.n >= 2u) {
		span += f.xlast - f.xfirst;
		periods += f.n - 1u;
	}
	if (periods) {
		out->period_samples = span / (float)periods;
		out->period_valid = out->period_samples > 0.0f;
	}

	/* Duty over [first, last) of one direction = whole cycles, independent of window phase. */
	const struct crossings *w = r.n >= 2u ? &r : f.n >= 2u ? &f : NULL;
	uint16_t a = w ? w->first : 0u, b = w ? w->last : n, cnt = 0;

	for (uint16_t i = a; i < b; i++) {
		cnt += 2u * s[i] > mid2;
	}
	out->duty_pct = (float)cnt * 100.0f / (float)(b - a);
}

/* low/high thresholds of the trimmed span, linear interpolation; first edge of each direction only. */
static void edges(const uint8_t *s, uint16_t n, uint8_t rlo, uint8_t rhi, a2k_measure_t *out)
{
	float amp = (float)rhi - (float)rlo;

	if (amp < 1.0f) {
		return;
	}
	float l10 = rlo + 0.10f * amp, l90 = rlo + 0.90f * amp;
	float r0 = -1.0f, r1 = -1.0f, f0 = -1.0f, f1 = -1.0f;

	for (uint16_t i = 1; i < n; i++) {
		float p = s[i - 1], c = s[i], base = (float)(i - 1u);

		if (r0 < 0.0f && p < l10 && c >= l10) {
			r0 = base + (l10 - p) / (c - p);
		}
		if (r0 >= 0.0f && r1 < 0.0f && p < l90 && c >= l90) {
			r1 = base + (l90 - p) / (c - p);
		}
		if (f0 < 0.0f && p > l90 && c <= l90) {
			f0 = base + (l90 - p) / (c - p);
		}
		if (f0 >= 0.0f && f1 < 0.0f && p > l10 && c <= l10) {
			f1 = base + (l10 - p) / (c - p);
		}
	}
	out->rise_valid = r0 >= 0.0f && r1 >= r0;
	out->rise_samples = out->rise_valid ? r1 - r0 : 0.0f;
	out->fall_valid = f0 >= 0.0f && f1 >= f0;
	out->fall_samples = out->fall_valid ? f1 - f0 : 0.0f;
}

void a2k_measure(const uint8_t *samples, uint16_t n, a2k_measure_t *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (samples == NULL || n < 2u) {
		return;
	}
	uint16_t hist[256] = { 0 };
	uint8_t smin = samples[0], smax = samples[0];
	uint32_t sum = 0;
	uint64_t sum_sq = 0;   /* 65535 * 255^2 overflows uint32 */

	for (uint16_t i = 0; i < n; i++) {
		uint8_t v = samples[i];

		smin = v < smin ? v : smin;
		smax = v > smax ? v : smax;
		sum += v;
		sum_sq += (uint32_t)v * v;
		hist[v]++;
	}
	out->valid = true;
	out->min = smin;
	out->max = smax;
	out->pp = smax - smin;
	out->mean = (float)sum / (float)n;

	/* Variance as (n*sum_sq - sum^2) / n^2: subtract exactly in integers before rounding. */
	uint64_t num = (uint64_t)n * sum_sq - (uint64_t)sum * sum;

	out->ac_rms = sqrtf((float)num) / (float)n;

	uint8_t rlo, rhi;

	trimmed_span(hist, n, smin, smax, &rlo, &rhi);
	out->pp_robust = rhi - rlo;

	out->level_valid = out->pp >= A2K_MEASURE_MIN_PP;
	if (!out->level_valid) {
		return;
	}
	cycles_and_duty(samples, n, out);
	edges(samples, n, rlo, rhi, out);
}

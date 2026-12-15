#include "a2k/dsp/meter.h"

#include <string.h>
#include "a2k/dsp/scale.h"

uint32_t a2k_meter_isqrt(uint64_t x)
{
	uint64_t r = 0, bit = 1ull << 62;

	while (bit > x) {
		bit >>= 2;
	}
	while (bit) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

void a2k_meter_reset(a2k_meter_acc_t *a)
{
	memset(a, 0, sizeof(*a));
}

static void acc_sample(a2k_meter_acc_t *a, uint8_t s, uint32_t w)
{
	int64_t d = (int)s - A2K_ZERO_CODE;

	a->sum += (int64_t)w * d;
	a->sumsq += (uint64_t)w * (uint64_t)(d * d);
	a->cnt += w;
}

void a2k_meter_add(a2k_meter_acc_t *a, const uint8_t *s, uint16_t n, uint32_t period_q8)
{
	uint32_t whole = n;     /* full-weight samples */
	uint32_t frac = 0;      /* weight of the sample after them, Q8 */
	bool periodic = false;

	if (!s || n == 0 || a->frames >= A2K_METER_MAX_FRAMES) {
		return;
	}
	if (period_q8 && ((uint64_t)n << 8) >= period_q8) {
		uint32_t k = (uint32_t)(((uint64_t)n << 8) / period_q8);
		uint32_t len = k * period_q8;      /* Q8, <= n << 8 */

		whole = len >> 8;
		frac = len & 0xff;
		periodic = true;
		a->period_q8 += period_q8;
		a->period_n++;
	}
	for (uint32_t i = 0; i < whole; i++) {
		acc_sample(a, s[i], 256);
	}
	if (frac && whole < n) {
		acc_sample(a, s[whole], frac);
	}
	a->periodic += periodic;
	a->frames++;
}

void a2k_meter_result(const a2k_meter_acc_t *a, uint32_t uv_per_code, int32_t zero_q, a2k_meter_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!a->cnt) {
		return;
	}
	int64_t cnt = (int64_t)a->cnt;
	int64_t mean = a->sum * (int64_t)uv_per_code / cnt;
	uint64_t num = a->cnt * a->sumsq - (uint64_t)(a->sum * a->sum);   /* cnt^2 * variance */
	int64_t ac = (int64_t)a2k_meter_isqrt(num) * (int64_t)uv_per_code / cnt;

	mean -= (int64_t)zero_q * (int64_t)uv_per_code / A2K_METER_ZERO_Q;
	out->valid = true;
	out->whole = a->periodic == a->frames;
	out->frames = a->frames;
	out->n_eff = (uint32_t)(a->cnt >> 8);
	out->mean_uv = (int32_t)mean;
	out->acrms_uv = (uint32_t)ac;
	out->rms_uv = a2k_meter_isqrt((uint64_t)(ac * ac + mean * mean));
	out->period_q8 = a->period_n ? (uint32_t)(a->period_q8 / a->period_n) : 0;
}

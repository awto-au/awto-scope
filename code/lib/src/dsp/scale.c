#include "a2k/dsp/scale.h"

#include <math.h>
#include <stdio.h>

const uint64_t a2k_tb_ns[] = {
	5ull, 10ull, 20ull, 50ull, 100ull, 200ull, 500ull,
	1000ull, 2000ull, 5000ull, 10000ull, 20000ull, 50000ull, 100000ull, 200000ull, 500000ull,
	1000000ull, 2000000ull,
	5000000ull, 10000000ull, 20000000ull, 50000000ull, 100000000ull, 200000000ull, 500000000ull,
	1000000000ull, 2000000000ull, 5000000000ull, 10000000000ull, 20000000000ull, 50000000000ull,
	100000000000ull, 200000000000ull, 500000000000ull,
};
const uint8_t a2k_tb_count = sizeof(a2k_tb_ns) / sizeof(a2k_tb_ns[0]);

int a2k_tb_decim(uint64_t tb_ns, uint16_t depth)
{
	uint64_t need_ps = (uint64_t)A2K_HDIV * tb_ns * 1000u;

	for (int d = 0; d <= A2K_DECIM_MAX; d++) {
		if ((uint64_t)depth * A2K_SAMPLE_PS << d >= need_ps) {
			return d;
		}
	}
	return -1;
}

int a2k_tb_ceil(float ns)
{
	for (int i = 0; i < a2k_tb_count; i++) {
		if ((float)a2k_tb_ns[i] >= ns * (1.0f - 1e-6f)) {
			return i;
		}
	}
	return -1;
}

float a2k_pow10f(int e)
{
	float v = 1.0f;

	for (int n = e < 0 ? -e : e; n > 0; n--) {
		v *= 10.0f;
	}
	return e < 0 ? 1.0f / v : v;
}

float a2k_sample_s(uint8_t decim)
{
	return (float)A2K_SAMPLE_PS * 1e-12f * (float)(1u << decim);
}

float a2k_volts_per_code(uint16_t mv_per_div)
{
	return (float)mv_per_div / 1000.0f / A2K_CODES_PER_DIV;
}

void a2k_fmt_si(char *buf, size_t n, float v, const char *unit)
{
	static const char *const pfx[] = { "p", "n", "\xc2\xb5", "m", "", "k", "M" };   /* UTF-8 micro; [4] = none */
	static const int pow10[] = { 1, 10, 100 };

	if (isnan(v) || isinf(v)) {
		snprintf(buf, n, "---");
		return;
	}
	const char *sign = v < 0 ? "-" : "";
	float a = fabsf(v);
	int e = 4;

	if (a == 0.0f) {
		snprintf(buf, n, "0%s", unit);
		return;
	}
	while (a < 1.0f && e > 0) {
		a *= 1000.0f;
		e--;
	}
	while (a >= 1000.0f && e < 6) {
		a /= 1000.0f;
		e++;
	}
	int dec = a < 10.0f ? 2 : a < 100.0f ? 1 : 0;
	long r = lroundf(a * (float)pow10[dec]);

	if (r >= 1000) {                       /* rounding carried into a new digit */
		if (dec > 0) {
			dec--;
		} else if (e < 6) {
			e++;
			dec = 2;
		}
		r = (r + 5) / 10;
	}
	const char *p = pfx[e];

	if (dec == 0) {
		snprintf(buf, n, "%s%ld%s%s", sign, r, p, unit);
	} else {
		snprintf(buf, n, "%s%ld.%0*ld%s%s", sign, r / pow10[dec], dec, r % pow10[dec], p, unit);
	}
}

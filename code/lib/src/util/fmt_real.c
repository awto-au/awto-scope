#include "a2k/util/fmt_real.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct pw {
	uint64_t m;   /* 10^(+-2^i) = m * 2^e, m normalised to [2^63, 2^64) */
	int16_t  e;
};

static const struct pw POS[] = {
	{ 0xa000000000000000ull, -60 }, { 0xc800000000000000ull, -57 }, { 0x9c40000000000000ull, -50 },
	{ 0xbebc200000000000ull, -37 }, { 0x8e1bc9bf04000000ull, -10 }, { 0x9dc5ada82b70b59eull, 43 },
};
static const struct pw NEG[] = {
	{ 0xcccccccccccccccdull, -67 }, { 0xa3d70a3d70a3d70aull, -70 }, { 0xd1b71758e219652cull, -77 },
	{ 0xabcc77118461cefdull, -90 }, { 0xe69594bec44de15bull, -117 }, { 0xcfb11ead453994baull, -170 },
};

/* High 64 bits of a * b, renormalised; *e is the combined binary exponent, *exact clears on a dropped bit. */
static uint64_t mul_norm(uint64_t a, uint64_t b, int *e, bool *exact)
{
	uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
	uint64_t p = a0 * b0, q = a0 * b1, r = a1 * b0;
	uint64_t hi = a1 * b1 + (q >> 32) + (r >> 32) + (((p >> 32) + (uint32_t)q + (uint32_t)r) >> 32);

	if (a * b != 0) {
		*exact = false;
	}
	*e += 64;
	if (!(hi >> 63)) {
		hi <<= 1;
		(*e)--;
	}
	return hi;
}

/* Integer v = m * 2^e (-63 <= e <= 0, no fraction) divided by 10^n, rounded half to even; false if not applicable. */
static bool int_div(uint64_t m, int e, unsigned n, uint32_t *out)
{
	if (e > 0 || e < -63 || n > 19 || (m & ((1ull << -e) - 1))) {
		return false;
	}
	uint64_t i = m >> -e, den = 1;

	for (unsigned j = 0; j < n; j++) {
		den *= 10;
	}
	uint64_t d = i / den, r = i % den, half = den / 2;

	if (r > half || (r == half && (d & 1))) {
		d++;
	}
	*out = d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
	return true;
}

/* round(m * 2^e * 10^s) as an integer < 2^32; m normalised. Exact ties go to even like printf. */
static uint32_t scaled(uint64_t m, int e, int s)
{
	const struct pw *t = s < 0 ? NEG : POS;
	unsigned n = (unsigned)(s < 0 ? -s : s);
	bool exact = true;
	uint32_t out;

	if (s < 0 && int_div(m, e, n, &out)) {
		return out;
	}
	for (int i = 0; i < 6; i++) {
		if (n & (1u << i)) {
			m = mul_norm(m, t[i].m, &e, &exact);
			e += t[i].e;
		}
	}
	int sh = -e;

	if (sh <= 0) {
		return UINT32_MAX;
	}
	if (sh >= 64) {
		return sh == 64 ? 1 : 0;
	}
	uint64_t d = m >> sh;
	bool half = (m >> (sh - 1)) & 1, below = (m & ((1ull << (sh - 1)) - 1)) != 0;

	if (half && (below || !exact || (d & 1))) {
		d++;
	}
	return d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
}

/* Correctly rounded 'digits' decimal digits of m * 2^e into dg; returns the decimal exponent k. */
static int gen_digits(uint64_t m, int e, int digits, char *dg)
{
	int b2 = e + 63;                                 /* v in [2^b2, 2^(b2+1)) */
	int k = (b2 * 78913) >> 18;                      /* floor(b2 * log10 2), may be 1 low or high */
	uint32_t lim = 1;

	for (int i = 1; i < digits; i++) {
		lim *= 10;                               /* 10^(digits-1) */
	}
	uint32_t d = scaled(m, e, digits - 1 - k);

	for (int i = 0; i < 3; i++) {
		if (d >= lim * 10u && d != UINT32_MAX) {
			k++;
		} else if (d < lim) {
			k--;
		} else {
			break;
		}
		d = scaled(m, e, digits - 1 - k);
	}
	for (int i = digits - 1; i >= 0; i--) {
		dg[i] = (char)('0' + d % 10u);
		d /= 10u;
	}
	return k;
}

/* %g layout of digits dg (nd significant, decimal exponent k) at p; NUL-terminated. */
static void put_g(char *p, const char *dg, int nd, int k, int digits)
{
	if (k < -4 || k >= digits) {
		*p++ = dg[0];
		if (nd > 1) {
			*p++ = '.';
			memcpy(p, dg + 1, (size_t)(nd - 1));
			p += nd - 1;
		}
		*p++ = 'e';
		*p++ = k < 0 ? '-' : '+';
		unsigned a = (unsigned)(k < 0 ? -k : k);

		if (a >= 100) {
			*p++ = (char)('0' + a / 100);
		}
		*p++ = (char)('0' + a / 10 % 10);
		*p++ = (char)('0' + a % 10);
		*p = 0;
	} else if (k < 0) {
		*p++ = '0';
		*p++ = '.';
		for (int i = -1; i > k; i--) {
			*p++ = '0';
		}
		memcpy(p, dg, (size_t)nd);
		p += nd;
		*p = 0;
	} else {
		for (int i = 0; i <= k; i++) {
			*p++ = i < digits ? dg[i] : '0';
		}
		if (nd > k + 1) {
			*p++ = '.';
			memcpy(p, dg + k + 1, (size_t)(nd - k - 1));
			p += nd - k - 1;
		}
		*p = 0;
	}
}

size_t a2k_fmt_g(char *buf, size_t n, float v, int digits)
{
	char t[24];
	char *p = t;
	union { float f; uint32_t u; } x = { v };
	uint32_t bexp = (x.u >> 23) & 0xffu, frac = x.u & 0x7fffffu;

	if (digits < 1) {
		digits = 1;
	}
	if (digits > 9) {
		digits = 9;
	}
	if (x.u >> 31) {
		*p++ = '-';
	}
	if (bexp == 0xffu) {
		if (frac) {
			memcpy(t, "nan", 4);
		} else {
			memcpy(p, "inf", 4);
		}
	} else if (bexp == 0 && frac == 0) {
		memcpy(p, "0", 2);
	} else {
		uint64_t m = bexp ? (frac | 0x800000u) : frac;
		int e = (bexp ? (int)bexp - 150 : -149);
		int msb = 63 - __builtin_clzll(m);
		char dg[10];

		m <<= 63 - msb;
		e -= 63 - msb;
		int k = gen_digits(m, e, digits, dg);
		int nd = digits;

		while (nd > 1 && dg[nd - 1] == '0') {
			nd--;
		}
		put_g(p, dg, nd, k, digits);
	}
	size_t len = strlen(t);

	if (n == 0) {
		return 0;
	}
	if (len > n - 1) {
		len = n - 1;
	}
	memcpy(buf, t, len);
	buf[len] = 0;
	return len;
}

/* Host test for lib/src/util/fmt_real.c. Run: code/scripts/host_tests.py */
#include "a2k/util/fmt_real.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; if (s_fail < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } } while (0)

static void same(float v, int digits)
{
	char a[32], b[32];

	a2k_fmt_g(a, sizeof(a), v, digits);
	snprintf(b, sizeof(b), "%.*g", digits, (double)v);
	CHECK(!strcmp(a, b), "%.9g digits %d: '%s' want '%s'", (double)v, digits, a, b);
}

static void lit(float v, const char *want)
{
	char a[32];

	a2k_fmt_g(a, sizeof(a), v, 6);
	CHECK(!strcmp(a, want), "'%s' want '%s'", a, want);
}

static void test_literals(void)
{
	lit(2.08f, "2.08");
	lit(1000.0f, "1000");
	lit(9.9e37f, "9.9e+37");
	lit(1.12083f, "1.12083");
	lit(0.0f, "0");
	lit(-1.5f, "-1.5");
	lit(0.0002f, "0.0002");
	lit(1e-3f, "0.001");
	lit(123456.0f, "123456");
	lit(1234567.0f, "1.23457e+06");
	lit(0.00001234f, "1.234e-05");
	lit(2.5e-9f, "2.5e-09");
	lit(1e10f, "1e+10");
	lit(999999.5f, "1e+06");
	lit(1e-45f, "1.4013e-45");
	lit(3.4028235e38f, "3.40282e+38");
	lit(INFINITY, "inf");
	lit(-INFINITY, "-inf");
	lit(NAN, "nan");
	lit(-0.0f, "-0");
}

static void test_vs_printf(void)
{
	static const char *const dec[] = { "0.1", "0.2", "0.3", "3.3", "5e-9", "1e-9", "12.5", "60", "0.5", "1e37", "9.9e37",
		"100000", "99999.95", "0.00099999", "1e-5", "1e-4", "123456789", "16777216", "0.000123456" };
	uint32_t seed = 12345;

	for (unsigned i = 0; i < sizeof(dec) / sizeof(dec[0]); i++) {
		for (int d = 1; d <= 9; d++) {
			same(strtof(dec[i], NULL), d);
			same(-strtof(dec[i], NULL), d);
		}
	}
	for (long i = 0; i < 400000; i++) {
		union { uint32_t u; float f; } x;

		seed = seed * 1664525u + 1013904223u;
		x.u = seed;
		if (!isfinite(x.f)) {
			continue;
		}
		same(x.f, 6);
		same(x.f, 1 + (int)(i % 9));
	}
	for (long i = 0; i < 200000; i++) {   /* short decimals: where rounding ties live */
		char b[32];

		seed = seed * 1664525u + 1013904223u;
		snprintf(b, sizeof(b), "%ue%d", (unsigned)(seed >> 8) % 10000000u, (int)(seed % 60u) - 40);
		same(strtof(b, NULL), 6);
	}
}

static void test_trunc(void)
{
	char b[4];

	CHECK(a2k_fmt_g(b, sizeof(b), 1234.5f, 6) == 3 && !strcmp(b, "123"), "trunc '%s'", b);
	CHECK(a2k_fmt_g(b, 0, 1.0f, 6) == 0, "n=0");
}

int main(void)
{
	test_literals();
	test_vs_printf();
	test_trunc();
	printf("%s\n", s_fail ? "FAIL" : "ok");
	return s_fail != 0;
}

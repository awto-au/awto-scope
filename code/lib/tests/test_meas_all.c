/* Host test for lib/src/dsp/meas_all.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/meas_all.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)
#define NEAR(a, b, tol) (fabsf((a) - (b)) <= (tol))

/* Square wave 100..200, period 32 samples, 12 high / 20 low, 256 samples */
static void test_square(void)
{
	uint8_t s[256];
	struct a2k_meas_all m;

	for (int i = 0; i < 256; i++) {
		s[i] = (i % 32) < 12 ? 200 : 100;
	}
	a2k_meas_all(s, 256, &m);
	CHECK(m.ok[A2K_M_MAX] && m.v[A2K_M_MAX] == 200 && m.v[A2K_M_MIN] == 100, "min/max");
	CHECK(m.v[A2K_M_PKPK] == 100, "pkpk %g", (double)m.v[A2K_M_PKPK]);
	CHECK(m.ok[A2K_M_VTOP] && m.v[A2K_M_VTOP] == 200 && m.v[A2K_M_VBASE] == 100, "top/base");
	CHECK(m.v[A2K_M_VMID] == 150 && m.v[A2K_M_VAMP] == 100, "mid/amp");
	CHECK(m.ok[A2K_M_PERIOD] && NEAR(m.v[A2K_M_PERIOD], 32.0f, 0.01f), "period %g", (double)m.v[A2K_M_PERIOD]);
	CHECK(NEAR(m.v[A2K_M_FREQ], 1.0f / 32.0f, 1e-5f), "freq");
	CHECK(m.ok[A2K_M_PWIDTH] && NEAR(m.v[A2K_M_PWIDTH], 12.0f, 0.01f), "pwidth %g", (double)m.v[A2K_M_PWIDTH]);
	CHECK(NEAR(m.v[A2K_M_NWIDTH], 20.0f, 0.01f), "nwidth %g", (double)m.v[A2K_M_NWIDTH]);
	CHECK(NEAR(m.v[A2K_M_PDUTY], 37.5f, 0.01f) && NEAR(m.v[A2K_M_NDUTY], 62.5f, 0.01f), "duty");
	CHECK(m.ok[A2K_M_OVERSHOOT] && m.v[A2K_M_OVERSHOOT] == 0 && m.v[A2K_M_PRESHOOT] == 0, "no shoot");
	CHECK(m.ok[A2K_M_RISE] && m.v[A2K_M_RISE] <= 1.0f, "rise %g", (double)m.v[A2K_M_RISE]);
	const char *u;

	CHECK(NEAR(a2k_meas_scaled(A2K_M_FREQ, m.v[A2K_M_FREQ], 0.02f, 1e-6f, &u), 31250.0f, 1.0f) &&
	      !strcmp(u, "Hz"), "freq scaled");
	CHECK(NEAR(a2k_meas_scaled(A2K_M_PKPK, 100, 0.02f, 1e-6f, &u), 2.0f, 1e-4f), "pkpk volts");
	CHECK(NEAR(a2k_meas_scaled(A2K_M_VTOP, 200, 0.02f, 1e-6f, &u), 1.44f, 1e-4f), "vtop volts");
}

/* Ramp-edged pulse with overshoot: rise time over a 10-sample ramp is 8 samples (10..90 %) */
static void test_edges(void)
{
	uint8_t s[256];
	struct a2k_meas_all m;

	for (int i = 0; i < 256; i++) {
		int ph = i % 64;

		s[i] = ph < 10 ? 100 + ph * 10 : ph < 32 ? 200 : ph < 42 ? 200 - (ph - 32) * 10 : 100;
	}
	s[12] = 210;   /* overshoot above top */
	a2k_meas_all(s, 256, &m);
	CHECK(m.ok[A2K_M_RISE] && NEAR(m.v[A2K_M_RISE], 8.0f, 0.5f), "rise %g", (double)m.v[A2K_M_RISE]);
	CHECK(m.ok[A2K_M_FALL] && NEAR(m.v[A2K_M_FALL], 8.0f, 0.5f), "fall %g", (double)m.v[A2K_M_FALL]);
	CHECK(m.ok[A2K_M_OVERSHOOT] && NEAR(m.v[A2K_M_OVERSHOOT], 10.0f, 0.1f), "overshoot %g",
	      (double)m.v[A2K_M_OVERSHOOT]);
	CHECK(NEAR(m.v[A2K_M_PERIOD], 64.0f, 0.5f), "period %g", (double)m.v[A2K_M_PERIOD]);
}

/* Noisy sine, raw and as (min, max) pair frames ordered along the waveform (aw2 ring frames): period must not chatter */
static void test_noisy_period(void)
{
	enum { N = 256, K = 23, PER = 85 };   /* 3 periods in 256 frame bytes */
	uint8_t raw[N], pair[N];
	struct a2k_meas_all m;
	unsigned seed = 12345;

	for (int i = 0; i < N; i++) {
		seed = seed * 1103515245u + 12345u;
		raw[i] = (uint8_t)(128 + (int)lroundf(20.0f * sinf(6.2831853f * (float)i / PER)) + (int)((seed >> 16) % 7) - 3);
	}
	a2k_meas_all(raw, N, &m);
	CHECK(m.ok[A2K_M_PERIOD] && NEAR(m.v[A2K_M_PERIOD], PER, 2.0f), "noisy raw period %g", (double)m.v[A2K_M_PERIOD]);

	int prev = 128;

	for (int j = 0; j < N; j += 2) {
		int mn = 255, mx = 0;

		for (int q = 0; q < 2 * K; q++) {   /* 2K ring bytes at 1 / K frame byte spacing, noise on each */
			float ph = 6.2831853f * ((float)j + (float)q / K) / PER;

			seed = seed * 1103515245u + 12345u;
			int v = 128 + (int)lroundf(20.0f * sinf(ph)) + (int)((seed >> 16) % 7) - 3;

			mn = v < mn ? v : mn;
			mx = v > mx ? v : mx;
		}
		if (abs(prev - mn) > abs(prev - mx)) {
			int t = mn; mn = mx; mx = t;
		}
		pair[j] = (uint8_t)mn;
		pair[j + 1] = (uint8_t)mx;
		prev = mx;
	}
	a2k_meas_all_env(pair, N, &m);
	CHECK(m.ok[A2K_M_PERIOD] && NEAR(m.v[A2K_M_PERIOD], PER, 3.0f), "pair period %g", (double)m.v[A2K_M_PERIOD]);
	CHECK(m.ok[A2K_M_FREQ] && NEAR(m.v[A2K_M_FREQ], 1.0f / PER, 0.0005f), "pair freq %g", (double)m.v[A2K_M_FREQ]);
	CHECK(m.ok[A2K_M_PKPK] && m.v[A2K_M_PKPK] >= 40, "pair pkpk %g", (double)m.v[A2K_M_PKPK]);
}

static void test_flat(void)
{
	uint8_t s[256];
	struct a2k_meas_all m;

	memset(s, 130, sizeof(s));
	a2k_meas_all(s, 256, &m);
	CHECK(m.ok[A2K_M_MEAN] && m.v[A2K_M_MEAN] == 130 && m.ok[A2K_M_PKPK] && m.v[A2K_M_PKPK] == 0, "flat basics");
	CHECK(!m.ok[A2K_M_FREQ] && !m.ok[A2K_M_RISE] && !m.ok[A2K_M_VTOP], "flat has no timing or levels");
	a2k_meas_all(s, 1, &m);
	CHECK(!m.ok[A2K_M_MEAN], "short record");
	CHECK(!strcmp(a2k_meas_name(A2K_M_NDUTY), "-Duty") && !strcmp(a2k_meas_name(99), ""), "names");
}

int main(void)
{
	test_square();
	test_edges();
	test_noisy_period();
	test_flat();
	printf("test_meas_all: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

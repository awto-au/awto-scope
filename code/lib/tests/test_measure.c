/* Host test for lib/src/dsp/measure.c (compiles the real file). Run: code/scripts/host_tests.py */
#include "a2k/dsp/measure.h"

#include <math.h>
#include <stdio.h>

#define N 256
static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)
#define NEAR(a, b, tol) (fabsf((float)(a) - (float)(b)) <= (tol))

static void test_flat(void)
{
	uint8_t s[N];
	a2k_measure_t m;

	for (int i = 0; i < N; i++) {
		s[i] = 100;
	}
	a2k_measure(s, N, &m);
	CHECK(m.valid && m.pp == 0 && NEAR(m.mean, 100, 1e-4f) && m.ac_rms == 0.0f, "flat");
	CHECK(!m.level_valid && !m.cycles_valid && !m.period_valid, "flat: no timing");
}

static void test_short(void)
{
	uint8_t s[1] = { 5 };
	a2k_measure_t m;

	a2k_measure(s, 1, &m);
	CHECK(!m.valid, "n=1 invalid");
	a2k_measure(NULL, 10, &m);
	CHECK(!m.valid, "NULL invalid");
}

/* Non-integer period: interpolation must recover it to well under a sample. */
static void test_sine(void)
{
	const float period = 37.3f, amp = 100.0f, mid = 128.0f;
	uint8_t s[N];
	a2k_measure_t m;

	for (int i = 0; i < N; i++) {
		s[i] = (uint8_t)lroundf(mid + amp * sinf(2.0f * (float)M_PI * (float)i / period + 0.4f));
	}
	a2k_measure(s, N, &m);
	CHECK(m.level_valid, "sine level");
	CHECK(m.pp >= 199 && m.pp <= 200, "sine pp %u", m.pp);
	CHECK(NEAR(m.mean, mid, 1.5f), "sine mean %f", m.mean);
	CHECK(NEAR(m.ac_rms, amp / sqrtf(2.0f), 1.0f), "sine rms %f", m.ac_rms);
	CHECK(m.period_valid && NEAR(m.period_samples, period, 0.05f), "sine period %f", m.period_samples);
	CHECK(NEAR(m.duty_pct, 50.0f, 2.0f), "sine duty %f", m.duty_pct);
	CHECK(m.cycles == 7, "sine cycles %u", m.cycles);   /* 6.86 periods, opens high: 6 rising, 7 falling */
}

/* Square, quarter duty, period 40, with noise spikes the trimmed span must ignore. */
static void test_square(void)
{
	uint8_t s[N];
	a2k_measure_t m;

	for (int i = 0; i < N; i++) {
		s[i] = (i + 5) % 40 < 10 ? 200 : 50;
	}
	s[37] = 255;    /* lone spike in a high phase: raw pp grows, trimmed does not */
	a2k_measure(s, N, &m);
	CHECK(m.pp == 205 && m.pp_robust == 150, "square pp %u robust %u", m.pp, m.pp_robust);
	CHECK(m.period_valid && NEAR(m.period_samples, 40.0f, 0.01f), "square period %f", m.period_samples);
	CHECK(NEAR(m.duty_pct, 25.0f, 0.5f), "square duty %f", m.duty_pct);
}

/* Two periods, opening high: one rising crossing but two falling ones still give the period. */
static void test_falling_only(void)
{
	uint8_t s[N];
	a2k_measure_t m;

	for (int i = 0; i < N; i++) {
		s[i] = i % 128 < 64 ? 200 : 60;
	}
	a2k_measure(s, N, &m);
	CHECK(m.period_valid && NEAR(m.period_samples, 128.0f, 0.01f), "falling period %f", m.period_samples);
	CHECK(NEAR(m.duty_pct, 50.0f, 0.5f), "falling duty %f", m.duty_pct);
}

/* Ramp edges: low-to-high thresholds of a 0..200 linear rise over 20 samples is 16 samples. */
static void test_edges(void)
{
	uint8_t s[N];
	a2k_measure_t m;

	for (int i = 0; i < N; i++) {
		int t = i % 128;

		s[i] = t < 20 ? (uint8_t)(t * 10) : t < 64 ? 200 : t < 84 ? (uint8_t)(200 - (t - 64) * 10) : 0;
	}
	a2k_measure(s, N, &m);
	CHECK(m.rise_valid && NEAR(m.rise_samples, 16.0f, 0.3f), "rise %f", m.rise_samples);
	CHECK(m.fall_valid && NEAR(m.fall_samples, 16.0f, 0.3f), "fall %f", m.fall_samples);
}

/* Constant-load worst case for the integer accumulators: n = 65535 at code 255. */
static void test_accumulators(void)
{
	static uint8_t s[65535];
	a2k_measure_t m;

	for (unsigned i = 0; i < sizeof(s); i++) {
		s[i] = i & 1 ? 255 : 0;
	}
	a2k_measure(s, (uint16_t)sizeof(s), &m);
	CHECK(NEAR(m.ac_rms, 127.5f, 0.01f), "big rms %f", m.ac_rms);
	CHECK(NEAR(m.mean, 127.5f, 0.01f), "big mean %f", m.mean);
}

int main(void)
{
	test_flat();
	test_short();
	test_sine();
	test_square();
	test_falling_only();
	test_edges();
	test_accumulators();
	printf("%s (%d failures)\n", s_fail ? "FAIL" : "PASS", s_fail);
	return s_fail != 0;
}

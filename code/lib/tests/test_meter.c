/* Host test for lib/src/dsp/meter.c (compiles the real file). Run: code/scripts/host_tests.py */
#include "a2k/dsp/meter.h"
#include "a2k/dsp/measure.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define N 256
static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#define UVPC 40000u   /* 1 V/div: 25 codes per div */

static void test_isqrt(void)
{
	CHECK(a2k_meter_isqrt(0) == 0 && a2k_meter_isqrt(1) == 1 && a2k_meter_isqrt(99) == 9, "isqrt small");
	CHECK(a2k_meter_isqrt(1000000000000ull) == 1000000u, "isqrt 1e12");
	CHECK(a2k_meter_isqrt(~0ull) == 0xffffffffu, "isqrt max");
}

static void test_dc(void)
{
	uint8_t s[N];
	a2k_meter_acc_t a;
	a2k_meter_t r;

	for (int i = 0; i < N; i++) {
		s[i] = 178;     /* +50 codes */
	}
	a2k_meter_reset(&a);
	for (int k = 0; k < 4; k++) {
		a2k_meter_add(&a, s, N, 0);
	}
	a2k_meter_result(&a, UVPC, 0, &r);
	CHECK(r.valid && r.mean_uv == 50 * (int)UVPC, "dc mean %d", (int)r.mean_uv);
	CHECK(r.acrms_uv == 0 && r.rms_uv == 50u * UVPC, "dc rms %u %u", r.acrms_uv, r.rms_uv);
	CHECK(r.n_eff == 4 * N && !r.whole && r.period_q8 == 0, "dc n_eff %u", r.n_eff);
	a2k_meter_result(&a, UVPC, 32, &r);     /* zero trim of 2 codes */
	CHECK(r.mean_uv == 48 * (int)UVPC, "zero trim %d", (int)r.mean_uv);
}

/* Non-integer period: whole-period window must recover amplitude and offset closely. */
static void test_sine(void)
{
	const float period = 37.3f, amp = 80.0f, off = 10.0f;
	uint8_t s[N];
	a2k_meter_acc_t a;
	a2k_meter_t r;
	a2k_measure_t m;

	for (int i = 0; i < N; i++) {
		s[i] = (uint8_t)lroundf(128.0f + off + amp * sinf(2.0f * (float)M_PI * (float)i / period));
	}
	a2k_measure(s, N, &m);
	uint32_t pq8 = (uint32_t)lroundf(m.period_samples * 256.0f);

	a2k_meter_reset(&a);
	a2k_meter_add(&a, s, N, pq8);
	a2k_meter_result(&a, UVPC, 0, &r);
	float mean = (float)r.mean_uv / UVPC, ac = (float)r.acrms_uv / UVPC, tot = (float)r.rms_uv / UVPC;
	CHECK(r.whole && fabsf(mean - off) < 0.15f, "sine mean %f", mean);
	CHECK(fabsf(ac - amp / sqrtf(2.0f)) < 0.3f, "sine acrms %f", ac);
	CHECK(fabsf(tot - sqrtf(ac * ac + mean * mean)) < 0.01f, "sine rms %f", tot);
	CHECK(fabsf((float)r.period_q8 / 256.0f - period) < 0.1f, "sine period %f", (float)r.period_q8 / 256.0f);
	CHECK(r.n_eff >= 6u * 37 && r.n_eff <= N, "sine n_eff %u", r.n_eff);

	/* Whole-record window leaks: the partial period biases the mean more than the windowed one. */
	a2k_meter_reset(&a);
	a2k_meter_add(&a, s, N, 0);
	a2k_meter_result(&a, UVPC, 0, &r);
	CHECK(fabsf((float)r.mean_uv / UVPC - off) > fabsf(mean - off), "window helps");
}

/* Averaging many frames of noisy DC resolves well under one code. */
static void test_noise_average(void)
{
	uint8_t s[N];
	a2k_meter_acc_t a;
	a2k_meter_t r;
	const float truth = 100.37f, sigma = 1.0f;

	srand(12345);
	a2k_meter_reset(&a);
	for (unsigned k = 0; k < A2K_METER_MAX_FRAMES; k++) {
		for (int i = 0; i < N; i++) {
			float u1 = ((float)rand() + 1.0f) / ((float)RAND_MAX + 2.0f), u2 = (float)rand() / (float)RAND_MAX;
			float g = sqrtf(-2.0f * logf(u1)) * cosf(2.0f * (float)M_PI * u2);

			s[i] = (uint8_t)lroundf(128.0f + truth + sigma * g);
		}
		a2k_meter_add(&a, s, N, 0);
	}
	a2k_meter_result(&a, UVPC, 0, &r);
	CHECK(r.frames == A2K_METER_MAX_FRAMES && r.n_eff == A2K_METER_MAX_FRAMES * N, "n_eff %u", r.n_eff);
	CHECK(fabsf((float)r.mean_uv / UVPC - truth) < 0.02f, "noise mean %f", (float)r.mean_uv / UVPC);
	/* a further frame is refused */
	a2k_meter_add(&a, s, N, 0);
	CHECK(a.frames == A2K_METER_MAX_FRAMES, "frame cap");
}

static void test_edge(void)
{
	a2k_meter_acc_t a;
	a2k_meter_t r;
	uint8_t s[N] = { 0 };

	a2k_meter_reset(&a);
	a2k_meter_result(&a, UVPC, 0, &r);
	CHECK(!r.valid, "empty invalid");
	a2k_meter_add(&a, s, N, 0);      /* all code 0: -128 */
	a2k_meter_result(&a, 312500, 0, &r);
	CHECK(r.mean_uv == -128 * 312500 && r.acrms_uv == 0, "extreme %d", (int)r.mean_uv);
}

int main(void)
{
	test_isqrt();
	test_dc();
	test_sine();
	test_noise_average();
	test_edge();
	if (!s_fail) {
		printf("test_meter: ok\n");
	}
	return s_fail ? 1 : 0;
}

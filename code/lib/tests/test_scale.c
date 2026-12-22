/* Host test for lib/src/dsp/scale.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/scale.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void fmt(float v, const char *unit, const char *want)
{
	char b[24];

	a2k_fmt_si(b, sizeof(b), v, unit);
	CHECK(!strcmp(b, want), "fmt %g -> '%s', want '%s'", (double)v, b, want);
}

static void test_fmt(void)
{
	fmt(1.2f, "V", "1.20V");
	fmt(0.5f, "V", "500mV");
	fmt(-2.72f, "V", "-2.72V");
	fmt(85.33e-9f, "s", "85.3ns");
	fmt(640e-9f, "s", "640ns");
	fmt(1.5625e6f, "Hz", "1.56MHz");
	fmt(0.0f, "V", "0V");
	fmt(9.996f, "V", "10.0V");
	fmt(999.6e-3f, "V", "1.00V");
	fmt(5e-9f, "s", "5.00ns");
	fmt(250e-6f, "A", "250\xc2\xb5" "A");
	fmt(NAN, "V", "---");
}

static void test_tb(void)
{
	/* 256 samples at full rate cover 12 div up to the finest stock step (A2K_SAMPLE_PS) */
	CHECK(a2k_tb_decim(5, 256) == 0, "5 ns/div decim %d", a2k_tb_decim(5, 256));
	CHECK(a2k_tb_decim(50, 256) == 0, "50 ns/div decim %d", a2k_tb_decim(50, 256));
	CHECK(a2k_tb_decim(100, 256) == 1, "100 ns/div decim %d", a2k_tb_decim(100, 256));
	CHECK(a2k_tb_decim(1000, 256) == 4, "1 us/div decim %d", a2k_tb_decim(1000, 256));
	CHECK(a2k_tb_decim(2000000, 256) == 15, "2 ms/div decim %d", a2k_tb_decim(2000000, 256));
	CHECK(a2k_tb_decim(5000000, 256) == -1, "5 ms/div out of range");
	for (int i = 0; i < A2K_TB_AW2_ROLL; i++) {   /* the 6144 B ring reaches every step below the roll steps */
		CHECK(a2k_tb_decim(a2k_tb_ns[i], 6144) >= 0, "step %d (%u ns) reachable", i,
		      (unsigned)a2k_tb_ns[i]);
	}
	CHECK(a2k_tb_decim(a2k_tb_ns[A2K_TB_AW2_ROLL], 6144) == -1 && a2k_tb_ns[A2K_TB_AW2_ROLL] == 100000000ull, "100 ms/div rolls");
	CHECK(a2k_tb_count == 34 && a2k_tb_ns[0] == 5 && a2k_tb_ns[33] == 500000000000ull, "34 steps");
	CHECK(a2k_tb_ns[A2K_TB_ROLL_FIRST] == 200000000ull, "roll starts at 200 ms/div");
	CHECK(a2k_tb_ceil(3e9) == 27, "ceil 3 s");
	CHECK(a2k_tb_ceil(1000) == 7 && a2k_tb_ceil(400) == 6 && a2k_tb_ceil(3e6) == 18 && a2k_tb_ceil(6e11) == -1, "ceil");
	CHECK(fabsf(a2k_sample_s(4) - 64e-9f) < 1e-12f, "sample_s");
	CHECK(fabsf(a2k_volts_per_code(500) - 0.02f) < 1e-7f, "volts_per_code");
}

int main(void)
{
	test_fmt();
	test_tb();
	printf("test_scale: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

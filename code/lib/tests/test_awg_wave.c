/* Host test for lib/src/dsp/awg_wave.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/awg_wave.h"

#include <stdio.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	struct a2k_awg_shape sq = { A2K_AWG_SQUARE, { 25 } };
	struct a2k_awg_shape rp = { A2K_AWG_RAMP, { 50 } };
	struct a2k_awg_shape sn = { A2K_AWG_SINE, { 0 } };
	struct a2k_awg_shape tr = { A2K_AWG_TRAP, { 20, 30, 10 } };
	unsigned hi = 0;

	CHECK(a2k_awg_freq_max(A2K_AWG_SQUARE) == 10000000u, "square max");
	CHECK(a2k_awg_freq_max(A2K_AWG_RAMP) == 1000000u, "ramp max");
	CHECK(a2k_awg_freq_max(A2K_AWG_SINE) == 25000000u, "sine max");
	CHECK(a2k_awg_freq_max(A2K_AWG_TRAP) == 5000000u, "trap max");
	CHECK(a2k_awg_freq_max(A2K_AWG_ARB3) == 25000000u, "arb max");

	CHECK(a2k_awg_dds_word(1000) == 17179, "1 kHz word %u", a2k_awg_dds_word(1000));
	CHECK(a2k_awg_dds_word(25000000u) == 429496729u, "25 MHz word %u", a2k_awg_dds_word(25000000u));

	CHECK(a2k_awg_freq_step(999) == 1 && a2k_awg_freq_step(1000) == 10, "step 1k");
	CHECK(a2k_awg_freq_step(100000) == 10 && a2k_awg_freq_step(100001) == 100, "step 100k");
	CHECK(a2k_awg_freq_step(1000001) == 10000, "step 1M");
	CHECK(a2k_awg_freq_move(A2K_AWG_SINE, 999, 1, 1) == 1000, "inc 999");
	CHECK(a2k_awg_freq_move(A2K_AWG_SINE, 1010, -1, 1) == 1000, "dec 1010");
	CHECK(a2k_awg_freq_move(A2K_AWG_SINE, 1000, -1, 1) == 999, "dec 1000");
	CHECK(a2k_awg_freq_move(A2K_AWG_SINE, 1, -1, 1) == 1, "floor 1 Hz");
	CHECK(a2k_awg_freq_move(A2K_AWG_SINE, 5, -1, 100) == 1, "floor with mult");
	CHECK(a2k_awg_freq_move(A2K_AWG_RAMP, 999999, 1, 1) == 1000000u, "ramp clamp");
	CHECK(a2k_awg_freq_move(A2K_AWG_RAMP, 1000000u, 1, 1) == 1000000u, "ramp stays");
	CHECK(a2k_awg_freq_move(A2K_AWG_SINE, 1, 1, 1) == 2, "1 -> 2");

	for (unsigned i = 0; i < A2K_AWG_PTS; i++) {
		hi += a2k_awg_sample(&sq, i) > 0;
	}
	CHECK(hi == 128, "square 25%% high count %u", hi);
	CHECK(a2k_awg_sample(&sn, 0) == 0 && a2k_awg_sample(&sn, 128) == A2K_AWG_FULL &&
	      a2k_awg_sample(&sn, 384) == -A2K_AWG_FULL, "sine quarter points");
	CHECK(a2k_awg_sample(&rp, 0) == -A2K_AWG_FULL && a2k_awg_sample(&rp, 255) == A2K_AWG_FULL, "ramp up");
	CHECK(a2k_awg_sample(&rp, 256) == A2K_AWG_FULL && a2k_awg_sample(&rp, 511) < -32000, "ramp down");
	CHECK(a2k_awg_sample(&tr, 0) == -A2K_AWG_FULL, "trap start low");
	CHECK(a2k_awg_sample(&tr, 102) == A2K_AWG_FULL, "trap rise end");
	CHECK(a2k_awg_sample(&tr, 200) == A2K_AWG_FULL, "trap high");
	CHECK(a2k_awg_sample(&tr, 400) == -A2K_AWG_FULL, "trap low tail");
	CHECK(a2k_awg_duty_ok(&tr) && !a2k_awg_duty_ok(&(struct a2k_awg_shape){ A2K_AWG_TRAP, { 50, 40, 20 } }),
	      "trap duty sum");
	CHECK(!a2k_awg_duty_ok(&(struct a2k_awg_shape){ A2K_AWG_SQUARE, { 0 } }), "square duty 0");
	printf("test_awg_wave: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

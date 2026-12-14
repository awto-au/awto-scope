/* Host test for lib/src/dsp/cal.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/cal.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	struct a2k_cal c;

	a2k_cal_unity(&c);
	a2k_cal_set_gain(&c, 0, 1.0869f);
	a2k_cal_set_gain(&c, 1, NAN);
	a2k_cal_set_gain(&c, 2, 0.1f);
	a2k_cal_set_gain(&c, 3, 2.5f);
	CHECK(c.gain[0][0][0] == 35616, "gain q15 %u", c.gain[0][0][0]);
	CHECK(c.gain[0][0][1] == A2K_CAL_UNITY && c.gain[0][0][2] == A2K_CAL_UNITY &&
	      c.gain[0][0][3] == A2K_CAL_UNITY, "bad floats not unity");
	CHECK(a2k_cal_step(1000) == 6 && a2k_cal_step(10) == 0 && a2k_cal_step(300) == -1, "step");
	CHECK(a2k_cal_gain(&c, 0, 0, 0) == 35616 && a2k_cal_gain(&c, 2, 0, 0) == A2K_CAL_UNITY &&
	      a2k_cal_gain(&c, 0, 0, -1) == A2K_CAL_UNITY && a2k_cal_gain(NULL, 0, 0, 0) == A2K_CAL_UNITY,
	      "gain lookup");

	uint16_t g = 35616;   /* 1.0869 */
	CHECK(a2k_cal_fwd(g, 128) == 128, "zero fixed");
	CHECK(a2k_cal_fwd(g, 228) == 237, "+100 -> %d", a2k_cal_fwd(g, 228));
	CHECK(a2k_cal_fwd(g, 28) == 19, "-100 -> %d", a2k_cal_fwd(g, 28));
	for (int code = 8; code <= 247; code++) {
		CHECK(abs(a2k_cal_inv(g, a2k_cal_fwd(g, code)) - code) <= 1, "round trip %d", code);
	}
	uint8_t s[4] = { 0, 128, 200, 255 };

	a2k_cal_apply(g, s, 4);
	CHECK(s[0] == 0 && s[1] == 128 && s[2] == 206 && s[3] == 255, "apply %u %u %u %u", s[0], s[1], s[2], s[3]);
	uint8_t u[2] = { 7, 9 };

	a2k_cal_apply(A2K_CAL_UNITY, u, 2);
	CHECK(u[0] == 7 && u[1] == 9, "unity no-op");
	if (!s_fail) {
		printf("test_cal: ok\n");
	}
	return s_fail != 0;
}

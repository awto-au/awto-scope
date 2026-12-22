/* Host test for lib/src/dsp/autoset.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/autoset.h"
#include "a2k/dsp/scale.h"

#include <stdio.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint16_t MV[10] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };

int main(void)
{
	/* 128 +- 60: fits at 1 V/div */
	CHECK(a2k_autoset_vdiv(MV, 10, 6, 68, 188) == 6, "fits stays");
	/* clipped: step up */
	CHECK(a2k_autoset_vdiv(MV, 10, 6, 0, 255) > 6, "clipped steps up");
	/* tall (128 +- 100): range 2.0 -> up */
	CHECK(a2k_autoset_vdiv(MV, 10, 6, 28, 228) == 7, "tall: %d", a2k_autoset_vdiv(MV, 10, 6, 28, 228));
	/* top of the table stays */
	CHECK(a2k_autoset_vdiv(MV, 10, 9, 0, 255) == 9, "top clamps");
	/* 12-code pp at 1 V/div: 1 V * 12/150 = 80 mV -> 100 mV step */
	CHECK(a2k_autoset_vdiv(MV, 10, 6, 122, 134) == 3, "small: %d", a2k_autoset_vdiv(MV, 10, 6, 122, 134));
	/* lowest range never steps down */
	CHECK(a2k_autoset_vdiv(MV, 10, 0, 126, 130) == 0, "bottom");
	/* ~4 periods over 12 div: period/3 per div, rounded up to a stock step */
	CHECK(a2k_autoset_tb(1e6) == 15, "1 kHz tb %d", a2k_autoset_tb(1e6));
	CHECK(a2k_autoset_tb(1e15) == -1, "out of range");
	printf("test_autoset: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

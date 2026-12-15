/* Host test for lib/src/dsp/acq_limit.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/acq_limit.h"

#include <stdio.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	CHECK(a2k_spi_ms(0, 18000000) == 1, "empty rounds up to 1");
	CHECK(a2k_spi_ms(518, 18000000) == 1, "518 B at 18 MHz = 0.23 ms -> 1");
	CHECK(a2k_spi_ms(2250, 18000000) == 1, "2250 B = exactly 1 ms");
	CHECK(a2k_spi_ms(2251, 18000000) == 2, "just over 1 ms -> 2");
	CHECK(a2k_spi_ms(100, 0) == 1, "zero rate guarded");
	CHECK(a2k_spi_ms(0xffffffffu, 1000) > 0, "no overflow");
	CHECK(a2k_acq_limit_ms(100) == 251, "100 -> 250 + 1, got %u", a2k_acq_limit_ms(100));
	CHECK(a2k_acq_limit_ms(1) == 4, "1 -> ceil(2.5) + 1, got %u", a2k_acq_limit_ms(1));
	CHECK(a2k_acq_limit_ms(0) == 1, "0 -> 1");
	printf("test_acq_limit: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

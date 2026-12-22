/* Host test for lib/src/util/hexarg.c. Run: code/scripts/host_tests.py */
#include "a2k/util/hexarg.h"

#include <stdio.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void test_hex(void)
{
	uint32_t v = 0;

	CHECK(a2k_parse_hex("1f10", 0xFFFF, &v) && v == 0x1F10, "1f10 -> %x", v);
	CHECK(a2k_parse_hex("0x1f10", 0xFFFF, &v) && v == 0x1F10, "0x1f10");
	CHECK(a2k_parse_hex("1C00", 0xFFFF, &v) && v == 0x1C00, "1C00");
	CHECK(!a2k_parse_hex("1f10zz", 0xFFFF, &v), "trailing junk");
	CHECK(!a2k_parse_hex("10000", 0xFFFF, &v), "over max");
	CHECK(!a2k_parse_hex("", 0xFFFF, &v) && !a2k_parse_hex(NULL, 0xFFFF, &v), "empty/null");
	CHECK(!a2k_parse_hex("-1", 0xFFFF, &v), "negative");
	CHECK(!a2k_parse_hex("99999999999999999999", 0xFFFFFFFFu, &v), "overflow");
	CHECK(a2k_parse_num("10", 255, &v) && v == 10, "dec 10");
	CHECK(a2k_parse_num("0x10", 255, &v) && v == 16, "0x10");
	CHECK(!a2k_parse_num("256", 255, &v), "num over max");
}

static void test_marker(void)
{
	uint8_t rx[20] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x12 };

	CHECK(a2k_probe_marker(rx, 16) == 4, "marker at 4");
	rx[2] = 0x00;
	CHECK(a2k_probe_marker(rx, 16) == 2, "marker at 2 (zero dummy bytes)");
	rx[0] = 0x00;   /* command echo bytes are not a marker */
	for (int i = 2; i < 18; i++) {
		rx[i] = 0xFF;
	}
	CHECK(a2k_probe_marker(rx, 16) == -1, "absent");
	rx[17] = 0x00;
	CHECK(a2k_probe_marker(rx, 16) == 17, "last slot");
	rx[17] = 0xFF;
	rx[18] = 0x00;
	CHECK(a2k_probe_marker(rx, 16) == -1, "just past window");
}

static void test_relay(void)
{
	struct a2k_afe_step st[2];

	CHECK(a2k_afe_relay_seq(0x91, st) == 2 && st[0].value == 0x91 && st[0].wait_pulse &&
	      st[1].value == 0x90 && st[1].wait_settle, "coil lo");
	CHECK(a2k_afe_relay_seq(0x88, st) == 2 && st[1].value == 0x80, "coil hi");
	CHECK(a2k_afe_relay_seq(0x99, st) == 2 && st[1].value == 0x90, "both coils");
	CHECK(a2k_afe_relay_seq(0x10, st) == 1 && !st[0].wait_pulse, "no coil");
}

static void test_afe_plan(void)
{
	CHECK(a2k_afe_plan(false, 0x81, 0x81) == A2K_AFE_PULSE, "unknown state pulses");
	CHECK(a2k_afe_plan(true, 0x81, 0x81) == A2K_AFE_SKIP, "identical skips");
	CHECK(a2k_afe_plan(true, 0x81, 0xC1) == A2K_AFE_HOLD, "10 -> 20 mV holds");
	CHECK(a2k_afe_plan(true, 0x61, 0x71) == A2K_AFE_HOLD, "200 mV AC -> DC holds");
	CHECK(a2k_afe_plan(true, 0x61, 0xE1) == A2K_AFE_HOLD, "200 mV -> GND holds");
	CHECK(a2k_afe_plan(true, 0x08, 0x0C) == A2K_AFE_HOLD, "5 V BW on holds");
	CHECK(a2k_afe_plan(true, 0x61, 0x88) == A2K_AFE_PULSE, "200 -> 500 mV pulses");
	CHECK(a2k_afe_plan(true, 0x68, 0x01) == A2K_AFE_PULSE, "10 V -> 100 mV pulses");
	CHECK(a2k_afe_plan(true, 0x61, 0x63) == A2K_AFE_HOLD, "channel off holds");
}

static void test_dma(void)
{
	CHECK(!a2k_use_dma(15, 16) && a2k_use_dma(16, 16) && a2k_use_dma(1000, 16), "threshold");
}

int main(void)
{
	test_hex();
	test_marker();
	test_relay();
	test_afe_plan();
	test_dma();
	puts(s_fail ? "test_hexarg: FAIL" : "test_hexarg: ok");
	return s_fail != 0;
}

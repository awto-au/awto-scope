/* Host test for lib/src/dsp/dig_decode.c. Run: code/scripts/host_tests.py */
#include "a2k/dsp/dig_decode.h"

#include <stdio.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void put(uint8_t *w, unsigned k, unsigned sym, unsigned clocks)
{
	w[2 * k] = (clocks - 1) & 0xFF;
	w[2 * k + 1] = (uint8_t)((sym << 6) | (((clocks - 1) >> 8) & 0x3F));
}

int main(void)
{
	uint8_t w[16], out[40];

	/* 0 x 3 clocks (6 samples), (a=0, b=1) x 1, 1 x 2 clocks (4 samples), (a=1, b=0) x 1, 0 x 1 */
	put(w, 0, 0, 3);
	put(w, 1, 2, 1);
	put(w, 2, 3, 2);
	put(w, 3, 1, 1);
	put(w, 4, 0, 1);
	CHECK(a2k_dig_samples(w, 10) == 2 * (3 + 1 + 2 + 1 + 1), "samples %u", a2k_dig_samples(w, 10));
	/* trigger word = word 1: sample 0 = its a bit (0), sample 1 = b (1); then 4 ones, 1 0 */
	memset(out, 0, sizeof(out));
	a2k_dig_render(w, 10, 1, out, 20, 8, 0, 200, 50, 128);
	/* columns 0..1 are before the words' start (sample -8, -7: word 0 spans -6..-1): unknown */
	CHECK(out[0] == 128 && out[1] == 128, "before the ring: %u %u", out[0], out[1]);
	for (int c = 2; c < 8; c++) {
		CHECK(out[c] == 50, "col %d low, got %u", c, out[c]);
	}
	const uint8_t want[] = { 50, 200, 200, 200, 200, 200, 200, 50, 50, 50, 128 };   /* samples 0.. */

	for (unsigned i = 0; i < sizeof(want); i++) {
		CHECK(i + 8 >= 20 || out[8 + i] == want[i], "sample %u: got %u want %u", i, out[8 + i], want[i]);
	}
	/* shift 1: every second sample, columns 2..7: samples 0, 2, 4, 6, 8, 10 (past the words) */
	a2k_dig_render(w, 10, 1, out, 8, 2, 1, 200, 50, 128);
	CHECK(out[2] == 50 && out[3] == 200 && out[4] == 200 && out[5] == 200 && out[6] == 50 && out[7] == 128,
	      "shift 1: %u %u %u %u %u %u", out[2], out[3], out[4], out[5], out[6], out[7]);
	/* min/max: a 1-clock pulse (word 1: a=0, b=1 is a single high sample) inside wide low runs shows at any shift */
	put(w, 0, 0, 100);
	put(w, 1, 2, 1);
	put(w, 2, 0, 100);
	memset(out, 0, sizeof(out));
	a2k_dig_render_mm(w, 6, 1, out, 40, 20, 4, 200, 50, 128);   /* pair j window = 32 samples from (2j - 20) * 16 */
	int nhi = 0;

	for (int j = 0; j < 40; j += 2) {
		nhi += out[j + 1] == 200;
	}
	CHECK(nhi == 1 && out[20] == 50 && out[21] == 200, "narrow pulse: %d windows high, pair 10 = %u %u", nhi, out[20], out[21]);
	CHECK(out[0] == 128 && out[1] == 128, "before the words");
	/* dual: one sample per clock, each channel its own symbol bit: sym (b, a) = 0, 1 x 2, 2 x 1, 3 x 3, 0 x 1; trigger word 1 */
	put(w, 0, 0, 4);
	put(w, 1, 1, 2);
	put(w, 2, 2, 1);
	put(w, 3, 3, 3);
	put(w, 4, 0, 1);
	{
		uint8_t oa[16], ob[16];
		struct a2k_dig_stream sa, sb;

		a2k_dig_stream_init_dual(&sa, oa, 16, 4, 0, 200, 50, 128, false, -4, 0);
		a2k_dig_stream_init_dual(&sb, ob, 16, 4, 0, 200, 50, 128, false, -4, 1);
		a2k_dig_stream_feed(&sa, w, 10);
		a2k_dig_stream_feed(&sb, w, 6);
		a2k_dig_stream_feed(&sb, &w[6], 4);
		a2k_dig_stream_end(&sa);
		a2k_dig_stream_end(&sb);
		const uint8_t wa[] = { 50, 50, 50, 50, 200, 200, 50, 200, 200, 200, 50, 128 };   /* clocks -4 .. 6 */
		const uint8_t wb[] = { 50, 50, 50, 50, 50, 50, 200, 200, 200, 200, 50, 128 };

		for (unsigned i = 0; i < sizeof(wa); i++) {
			CHECK(oa[i] == wa[i] && ob[i] == wb[i], "dual col %u: a %u want %u, b %u want %u", i, oa[i], wa[i], ob[i], wb[i]);
		}
		a2k_dig_stream_init_dual(&sa, oa, 16, 2, 1, 200, 50, 128, true, -4, 1);   /* MINMAX, 2 clocks per column */
		a2k_dig_stream_feed(&sa, w, 10);
		a2k_dig_stream_end(&sa);
		CHECK(oa[2] == 50 && oa[3] == 200 && oa[4] == 50 && oa[5] == 200 && oa[6] == 128, "dual mm: %u %u %u %u %u", oa[2], oa[3], oa[4], oa[5], oa[6]);
	}
	printf("test_dig_decode: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

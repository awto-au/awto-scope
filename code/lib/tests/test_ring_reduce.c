/* Host test for lib/src/dsp/ring_reduce.c and the streaming digital decoder. Run: code/scripts/host_tests.py */
#include "a2k/dsp/dig_decode.h"
#include "a2k/dsp/ring_reduce.h"

#include <stdlib.h>
#include <string.h>

#include "test_check.h"
#include "test_dig_words.h"

static void feed_chunks(struct a2k_reduce *r, const uint8_t *b, size_t n, size_t chunk)
{
	for (size_t i = 0; i < n; i += chunk) {
		a2k_reduce_feed(r, b + i, n - i < chunk ? n - i : chunk);
	}
}

/* stride 2 equals feeding a de-interleaved copy, both parities, min/max */
static void check_stride(const uint8_t *in)
{
	for (unsigned par = 0; par < 2; par++) {
		uint8_t cp[300], o1[64], o2[64];
		struct a2k_reduce r1, r2;

		for (unsigned i = 0; i < 300; i++) {
			cp[i] = in[2 * i + par];
		}
		a2k_reduce_init(&r1, o1, 64, 2);
		a2k_reduce_init(&r2, o2, 64, 2);
		for (size_t i = 0; i < 240; i += 30) {
			a2k_reduce_feed_stride(&r1, &in[par + 2 * i], 30, 2);
			a2k_reduce_feed(&r2, &cp[i], 30);
		}
		CHECK(memcmp(o1, o2, 64) == 0 && r1.o == r2.o, "stride feed parity %u", par);
	}
}

static void check_short(const uint8_t *in)
{
	uint8_t out[4];
	struct a2k_reduce r;

	a2k_reduce_init(&r, out, 4, 2);
	a2k_reduce_feed(&r, in, 5);
	a2k_reduce_end(&r, 99);
	CHECK(out[2] == 99 && out[3] == 99, "short input padded: %u %u", out[2], out[3]);
}

static void pick_tests(void)
{
	const uint8_t d[6] = { 10, 11, 12, 13, 14, 15 };
	uint8_t o[6];

	CHECK(a2k_ring_pick(d, 6, 0, 0, o) == 3 && o[0] == 10 && o[1] == 12 && o[2] == 14, "pick even");
	CHECK(a2k_ring_pick(d, 6, 0, 1, o) == 3 && o[0] == 11 && o[2] == 15, "pick odd");
	CHECK(a2k_ring_pick(d, 6, 7, 1, o) == 3 && o[0] == 10 && o[1] == 12, "pick odd from an odd chunk start");
	CHECK(a2k_ring_pick(d, 1, 0, 1, o) == 0, "pick none");
}

/* A ring written linearly (sample t at address t % depth) frozen post + 1 samples after the trigger sample. */
static void oldest_tests(void)
{
	enum { DEPTH = 64 };
	const uint16_t post = DEPTH / 2 - 2;

	for (unsigned trig_t = 40; trig_t < 40 + 2 * DEPTH; trig_t += 7) {
		uint8_t ring[DEPTH];
		const unsigned newest = trig_t + post + 1;

		for (unsigned t = newest - (DEPTH - 1); t <= newest; t++) {
			ring[t % DEPTH] = (uint8_t)t;
		}
		const uint16_t o = a2k_ring_oldest((uint16_t)(trig_t % DEPTH), post, DEPTH);
		bool ok = true;

		for (unsigned i = 0; i < DEPTH; i++) {
			ok &= ring[(o + i) % DEPTH] == (uint8_t)(newest - (DEPTH - 1) + i);
		}
		CHECK(ok, "time order from the oldest (trigger sample %u)", trig_t);
		CHECK(ring[(o + DEPTH / 2) % DEPTH] == (uint8_t)trig_t, "trigger at depth / 2 (trigger sample %u)", trig_t);
		/* the converter of sample 0 is the oldest address parity; the picks of both parities cover the block once */
		uint8_t blk[DEPTH], pa[DEPTH], pb[DEPTH];

		for (unsigned i = 0; i < DEPTH; i++) {
			blk[i] = ring[(o + i) % DEPTH];
		}
		const size_t na = a2k_ring_pick(blk, DEPTH, o, 0, pa), nb = a2k_ring_pick(blk, DEPTH, o, 1, pb);

		CHECK(na + nb == DEPTH && (o & 1u ? pb[0] : pa[0]) == blk[0], "converter of sample 0, trigger sample %u", trig_t);
	}
}

int main(void)
{
	uint8_t in[600], out[256], ref[256];

	srand(316);
	for (size_t i = 0; i < sizeof(in); i++) {
		in[i] = (uint8_t)rand();
	}
	struct a2k_reduce r;

	a2k_reduce_init(&r, out, 256, 1);
	feed_chunks(&r, in, 256, 77);
	a2k_reduce_end(&r, 0);
	CHECK(!memcmp(out, in, 256), "k = 1 copy");
	a2k_reduce_init_mean(&r, out, 4, 3);
	feed_chunks(&r, in, 12, 5);
	a2k_reduce_end(&r, 9);
	for (unsigned j = 0; j < 4; j++) {
		CHECK(out[j] == (in[3 * j] + in[3 * j + 1] + in[3 * j + 2] + 1) / 3, "mean group %u", j);
	}
	for (unsigned k = 2; k <= 3; k++) {
		a2k_reduce_init(&r, out, 6, k);
		feed_chunks(&r, in, 6 * k, 5);
		a2k_reduce_end(&r, 7);
		for (unsigned j = 0; j < 3; j++) {
			uint8_t mn = 255, mx = 0;

			for (unsigned i = 0; i < 2 * k; i++) {
				const uint8_t v = in[j * 2 * k + i];

				mn = v < mn ? v : mn;
				mx = v > mx ? v : mx;
			}
			CHECK(out[2 * j] == mn && out[2 * j + 1] == mx, "k %u pair %u: %u %u want %u %u", k, j, out[2 * j], out[2 * j + 1], mn, mx);
		}
	}
	check_short(in);
	check_stride(in);
	struct a2k_il_acc acc = { 0 };

	a2k_il_acc_add(&acc, in, 4, 1);
	CHECK(acc.cnt[0] == 2 && acc.cnt[1] == 2 && acc.sum[1] == in[0] + in[2] && acc.sum[0] == in[1] + in[3], "il acc parity");

	/* streaming digital decode equals the whole-array render, any chunking, both modes */
	uint8_t w[200];
	const unsigned nw = 100;

	for (unsigned k = 0; k < nw; k++) {
		const unsigned len = 1 + (unsigned)rand() % (k % 7 == 0 ? 60 : 4);

		put(w, k, (unsigned)rand() & 3u, len);
	}
	for (unsigned mm = 0; mm < 2; mm++) {
		for (unsigned shift = 0; shift < 4; shift++) {
			for (unsigned tw = 5; tw < 90; tw += 29) {
				for (size_t chunk = 2; chunk <= 200; chunk *= 5) {
					uint8_t a[64], b[64];
					struct a2k_dig_stream s;
					const unsigned trig_col = 20;
					const int32_t pos0 = -(int32_t)a2k_dig_samples(w, 2 * tw);

					memset(a, 1, sizeof(a));
					memset(b, 2, sizeof(b));
					(mm ? a2k_dig_render_mm : a2k_dig_render)(w, 2 * nw, tw, a, 64, trig_col, shift, 200, 50, 128);
					a2k_dig_stream_init(&s, b, 64, trig_col, shift, 200, 50, 128, mm, pos0);
					for (size_t i = 0; i < 2 * nw; i += chunk) {
						a2k_dig_stream_feed(&s, w + i, 2 * nw - i < chunk ? 2 * nw - i : chunk);
					}
					a2k_dig_stream_end(&s);
					CHECK(!memcmp(a, b, 64), "stream mm %u shift %u tw %u chunk %zu differs", mm, shift, tw, chunk);
				}
			}
		}
	}
	pick_tests();
	oldest_tests();
	(void)ref;
	printf("test_ring_reduce: %s\n", s_fail ? "FAIL" : "PASS");
	return s_fail != 0;
}

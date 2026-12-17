#include "a2k/dsp/dig_decode.h"

static uint32_t word_samples(const uint8_t *w)
{
	return 2u * (((uint32_t)(w[0] | (w[1] & 0x3F) << 8)) + 1u);
}

uint32_t a2k_dig_samples(const uint8_t *w, size_t n_bytes)
{
	uint32_t n = 0;

	for (size_t i = 0; i + 1 < n_bytes; i += 2) {
		n += word_samples(&w[i]);
	}
	return n;
}

void a2k_dig_render(const uint8_t *w, size_t n_bytes, unsigned trig_word, uint8_t *out, size_t ncols,
		    unsigned trig_col, unsigned shift, uint8_t hi, uint8_t lo, uint8_t unknown)
{
	const size_t nw = n_bytes / 2;
	int32_t pos = 0;   /* sample index of the current word's first sample, from the trigger sample */

	for (size_t k = 0; k < nw && k < trig_word; k++) {
		pos -= (int32_t)word_samples(&w[2 * k]);
	}
	size_t k = 0;

	for (size_t j = 0; j < ncols; j++) {
		const int32_t s = (int32_t)((int32_t)((int32_t)j - (int32_t)trig_col) * (1 << shift));

		while (k < nw && s >= pos + (int32_t)word_samples(&w[2 * k])) {
			pos += (int32_t)word_samples(&w[2 * k]);
			k++;
		}
		if (k >= nw || s < pos) {
			out[j] = unknown;
			continue;
		}
		const unsigned bit = (w[2 * k + 1] >> (6 + (unsigned)((s - pos) & 1))) & 1u;

		out[j] = bit ? hi : lo;
	}
}

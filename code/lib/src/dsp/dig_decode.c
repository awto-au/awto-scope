#include "a2k/dsp/dig_decode.h"

static uint32_t word_samples(const uint8_t *w)
{
	return 2u * (((uint32_t)(w[0] | (w[1] & 0x3F) << 8)) + 1u);
}

uint32_t a2k_dig_word_samples(const uint8_t *w)
{
	return word_samples(w);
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

void a2k_dig_render_mm(const uint8_t *w, size_t n_bytes, unsigned trig_word, uint8_t *out, size_t ncols,
		       unsigned trig_col, unsigned shift, uint8_t hi, uint8_t lo, uint8_t unknown)
{
	const size_t nw = n_bytes / 2;
	int32_t pos = 0;   /* sample index of word k's first sample, from the trigger sample */

	for (size_t k = 0; k < nw && k < trig_word; k++) {
		pos -= (int32_t)word_samples(&w[2 * k]);
	}
	size_t k = 0;

	for (size_t j = 0; j + 1 < ncols; j += 2) {
		const int32_t s0 = (int32_t)(((int32_t)j - (int32_t)trig_col) * (1 << shift));
		const int32_t s1 = s0 + (2 << shift);
		unsigned seen = 0;   /* bit 0: a low sample seen, bit 1: a high one */

		while (k < nw && s0 >= pos + (int32_t)word_samples(&w[2 * k])) {
			pos += (int32_t)word_samples(&w[2 * k]);
			k++;
		}
		int32_t p = pos;

		for (size_t i = k; i < nw && p < s1; i++) {
			const int32_t len = (int32_t)word_samples(&w[2 * i]);
			const int32_t from = s0 > p ? s0 : p, to = s1 < p + len ? s1 : p + len;

			if (to > from) {
				const unsigned a = (w[2 * i + 1] >> 6) & 1u, b = (w[2 * i + 1] >> 7) & 1u;

				if (to - from >= 2) {
					seen |= 1u << a | 1u << b;
				} else {
					seen |= 1u << (((from - p) & 1) ? b : a);
				}
			}
			p += len;
		}
		out[j] = seen ? (seen & 1 ? lo : hi) : unknown;
		out[j + 1] = seen ? (seen & 2 ? hi : lo) : unknown;
	}
}

void a2k_dig_stream_init(struct a2k_dig_stream *s, uint8_t *out, size_t ncols, unsigned trig_col, unsigned shift,
			 uint8_t hi, uint8_t lo, uint8_t unknown, bool mm, int32_t first_pos)
{
	*s = (struct a2k_dig_stream){ .out = out, .ncols = ncols, .trig_col = trig_col, .shift = shift, .hi = hi, .lo = lo,
				      .unknown = unknown, .mm = mm, .pos = first_pos, .sel = -1 };
}

void a2k_dig_stream_init_dual(struct a2k_dig_stream *s, uint8_t *out, size_t ncols, unsigned trig_col, unsigned shift,
			      uint8_t hi, uint8_t lo, uint8_t unknown, bool mm, int32_t first_pos, unsigned sel)
{
	a2k_dig_stream_init(s, out, ncols, trig_col, shift, hi, lo, unknown, mm, first_pos);
	s->sel = (int)sel;
}

static void mm_close(struct a2k_dig_stream *s)
{
	s->out[s->j] = s->seen ? (s->seen & 1 ? s->lo : s->hi) : s->unknown;
	s->out[s->j + 1] = s->seen ? (s->seen & 2 ? s->hi : s->lo) : s->unknown;
	s->j += 2;
	s->seen = 0;
}

void a2k_dig_stream_feed(struct a2k_dig_stream *s, const uint8_t *w, size_t n_bytes)
{
	for (size_t i = 0; i + 1 < n_bytes; i += 2) {
		const int32_t p = s->pos, len = s->sel < 0 ? (int32_t)word_samples(&w[i]) : (int32_t)word_samples(&w[i]) / 2;
		const unsigned sym = w[i + 1] >> 6;

		if (!s->mm) {
			while (s->j < s->ncols) {
				const int32_t t = (int32_t)((int32_t)s->j - (int32_t)s->trig_col) * (1 << s->shift);

				if (t >= p + len) {
					break;
				}
				s->out[s->j++] = t < p ? s->unknown : ((sym >> (s->sel < 0 ? ((t - p) & 1) : (unsigned)s->sel)) & 1u) ? s->hi : s->lo;
			}
		} else {
			while (s->j + 1 < s->ncols) {
				const int32_t s0 = (int32_t)(((int32_t)s->j - (int32_t)s->trig_col) * (1 << s->shift));
				const int32_t s1 = s0 + (2 << s->shift);

				if (s0 >= p + len) {
					break;
				}
				const int32_t from = s0 > p ? s0 : p, to = s1 < p + len ? s1 : p + len;

				if (to > from) {
					const unsigned a = s->sel < 0 ? sym & 1u : (sym >> s->sel) & 1u;
					const unsigned b = s->sel < 0 ? (sym >> 1) & 1u : a;

					if (to - from >= 2) {
						s->seen |= 1u << a | 1u << b;
					} else {
						s->seen |= 1u << (((from - p) & 1) ? b : a);
					}
				}
				if (s1 > p + len) {
					break;
				}
				mm_close(s);
			}
		}
		s->pos = p + len;
	}
}

void a2k_dig_stream_end(struct a2k_dig_stream *s)
{
	if (!s->mm) {
		while (s->j < s->ncols) {
			s->out[s->j++] = s->unknown;
		}
		return;
	}
	while (s->j + 1 < s->ncols) {
		mm_close(s);
	}
}

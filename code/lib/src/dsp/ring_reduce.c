#include "a2k/dsp/ring_reduce.h"

void a2k_reduce_init(struct a2k_reduce *r, uint8_t *out, size_t ncols, unsigned k)
{
	*r = (struct a2k_reduce){ .out = out, .ncols = ncols, .k = k ? k : 1 };
}

void a2k_reduce_init_mean(struct a2k_reduce *r, uint8_t *out, size_t ncols, unsigned k)
{
	a2k_reduce_init(r, out, ncols, k);
	r->mean = true;
}

void a2k_reduce_feed(struct a2k_reduce *r, const uint8_t *b, size_t n)
{
	a2k_reduce_feed_stride(r, b, n, 1);
}

void a2k_reduce_feed_stride(struct a2k_reduce *r, const uint8_t *b, size_t n, size_t stride)
{
	for (size_t i = 0; i < n && r->o < r->ncols; i++) {
		const uint8_t v = b[i * stride];

		if (r->k == 1) {
			r->out[r->o++] = v;
			continue;
		}
		if (r->mean) {
			r->sum += v;
			if (++r->cnt == r->k) {
				r->out[r->o++] = (uint8_t)((r->sum + r->k / 2) / r->k);
				r->sum = r->cnt = 0;
			}
			continue;
		}
		if (r->cnt == 0) {
			r->mn = r->mx = v;
		} else if (v < r->mn) {
			r->mn = v;
		} else if (v > r->mx) {
			r->mx = v;
		}
		if (++r->cnt == 2 * r->k) {
			r->cnt = 0;
			r->out[r->o++] = r->mn;
			if (r->o < r->ncols) {
				r->out[r->o++] = r->mx;
			}
		}
	}
}

void a2k_reduce_end(struct a2k_reduce *r, uint8_t fill)
{
	while (r->o < r->ncols) {
		r->out[r->o++] = fill;
	}
}

void a2k_il_acc_add(struct a2k_il_acc *a, const uint8_t *b, size_t n, uint32_t first_index)
{
	for (size_t i = 0; i < n; i++) {
		const unsigned par = (first_index + i) & 1u;

		a->sum[par] += b[i];
		a->cnt[par]++;
		a->clipped |= b[i] == 0 || b[i] == 255;
	}
}

size_t a2k_ring_pick(const uint8_t *d, size_t n, uint32_t first_index, unsigned par, uint8_t *out)
{
	size_t o = 0;

	for (size_t i = (par ^ first_index) & 1u; i < n; i += 2) {
		out[o++] = d[i];
	}
	return o;
}

uint16_t a2k_ring_oldest(uint16_t wp_trig, uint16_t post, uint16_t depth)
{
	return (uint16_t)(((uint32_t)wp_trig + post + 2u) % depth);
}

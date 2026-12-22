/* Capture ring -> scope frame, fed in chunks (the ring does not fit in RAM). */
#ifndef A2K_DSP_RING_REDUCE_H
#define A2K_DSP_RING_REDUCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* k = 1: the bytes are copied. k > 1: each group of 2k bytes becomes (lowest, highest) in two output bytes. */
struct a2k_reduce {
	uint8_t *out;
	size_t ncols, o;
	unsigned k, cnt;
	uint8_t mn, mx;
	bool mean;
	uint32_t sum;
};
void a2k_reduce_init(struct a2k_reduce *r, uint8_t *out, size_t ncols, unsigned k);
/* Each group of k bytes becomes their mean in one output byte (unbiased: DC and RMS readings, no envelope). */
void a2k_reduce_init_mean(struct a2k_reduce *r, uint8_t *out, size_t ncols, unsigned k);
void a2k_reduce_feed(struct a2k_reduce *r, const uint8_t *b, size_t n);
/* n bytes taken from b at b[0], b[stride], ...: one parity of an interleaved ring, without a copy. */
void a2k_reduce_feed_stride(struct a2k_reduce *r, const uint8_t *b, size_t n, size_t stride);
/* Output bytes not reached (short input) are set to fill. */
void a2k_reduce_end(struct a2k_reduce *r, uint8_t fill);

/* Bytes of d (ring index first_index + i) whose index parity is par, copied to out; returns the count. */
size_t a2k_ring_pick(const uint8_t *d, size_t n, uint32_t first_index, unsigned par, uint8_t *out);

/* Ring address of the oldest sample of a frozen ring: wp_trig is the trigger sample, post + 1 samples follow it.
 * Reading depth bytes from here (wrapping) is time order, trigger at depth - post - 2. */
uint16_t a2k_ring_oldest(uint16_t wp_trig, uint16_t post, uint16_t depth);

/* Even/odd offset balance of ring bytes: sums per parity of the ring index, over a whole record. */
struct a2k_il_acc {
	int32_t sum[2];
	uint32_t cnt[2];
	uint8_t clipped;
};
void a2k_il_acc_add(struct a2k_il_acc *a, const uint8_t *b, size_t n, uint32_t first_index);

#endif

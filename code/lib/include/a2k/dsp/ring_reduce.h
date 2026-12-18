/* Capture ring -> scope frame, fed in chunks (the ring does not fit in RAM). */
#ifndef A2K_DSP_RING_REDUCE_H
#define A2K_DSP_RING_REDUCE_H

#include <stddef.h>
#include <stdint.h>

/* k = 1: the bytes are copied. k > 1: each group of 2k bytes becomes (lowest, highest) in two output bytes. */
struct a2k_reduce {
	uint8_t *out;
	size_t ncols, o;
	unsigned k, cnt;
	uint8_t mn, mx;
};
void a2k_reduce_init(struct a2k_reduce *r, uint8_t *out, size_t ncols, unsigned k);
void a2k_reduce_feed(struct a2k_reduce *r, const uint8_t *b, size_t n);
/* Output bytes not reached (short input) are set to fill. */
void a2k_reduce_end(struct a2k_reduce *r, uint8_t fill);

/* Even/odd offset balance of ring bytes: sums per parity of the ring index, over a whole record. */
struct a2k_il_acc {
	int32_t sum[2];
	uint32_t cnt[2];
	uint8_t clipped;
};
void a2k_il_acc_add(struct a2k_il_acc *a, const uint8_t *b, size_t n, uint32_t first_index);

#endif

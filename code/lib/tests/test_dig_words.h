/* Digital ring word writer shared by the dig_decode and ring_reduce tests. */
#ifndef A2K_TEST_DIG_WORDS_H
#define A2K_TEST_DIG_WORDS_H

#include <stdint.h>

static inline void put(uint8_t *w, unsigned k, unsigned sym, unsigned clocks)
{
	w[2 * k] = (clocks - 1) & 0xFF;
	w[2 * k + 1] = (uint8_t)((sym << 6) | (((clocks - 1) >> 8) & 0x3F));
}

#endif

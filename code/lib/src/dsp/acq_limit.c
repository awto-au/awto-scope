#include "a2k/dsp/acq_limit.h"

uint32_t a2k_spi_ms(uint32_t bytes, uint32_t hz)
{
	uint64_t bits_ms = (uint64_t)bytes * 8u * 1000u;
	uint32_t ms = hz ? (uint32_t)((bits_ms + hz - 1u) / hz) : 0u;

	return ms ? ms : 1u;
}

uint32_t a2k_acq_limit_ms(uint32_t worst_ms)
{
	return (2u * worst_ms * 5u + 3u) / 4u + 1u;   /* ceil(1.25 * 2 * worst) + 1 */
}

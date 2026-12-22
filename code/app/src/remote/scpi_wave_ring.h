#ifndef REMOTE_SCPI_WAVE_RING_H
#define REMOTE_SCPI_WAVE_RING_H

#include <scpi/scpi.h>

/* Block of the ring in time order, trigger at the middle; stride 2 keeps only the ring bytes of parity par (analog dual: one channel).
 * *first_conv (if given): converter of the block's first sample, 0 = ADC A (even ring address), 1 = ADC B. */
scpi_result_t scpi_wav_ring_data(scpi_t *ctx, unsigned int stride, unsigned int par, unsigned int *first_conv);

#endif
